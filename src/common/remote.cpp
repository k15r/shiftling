#include "remote.h"

#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_core_dump.h>
#include <nvs_flash.h>
#include <stdarg.h>

namespace remote {
namespace {

constexpr size_t kRingSize = 2 * 1024 * 1024;
constexpr size_t kMaxChunk = 16 * 1024;
constexpr size_t kMaxNameLength = 13;  // what fits into the Bluetooth advertisement

char* ring = nullptr;
char* chunk = nullptr;
size_t totalWritten = 0;  // absolute offset of the next byte
SemaphoreHandle_t lock = nullptr;
WebServer server(80);
bool updateAllowed = false;
volatile bool servicesUp = false;
std::string (*statusProvider)() = nullptr;
void (*addProgramRoutes)(WebServer&) = nullptr;

// Phones refuse passwords shorter than 8 characters. This one is no secret: it
// only keeps the home network's password from being typed over an open network.
constexpr char kSetupPassword[] = "shiftling";
constexpr int kBootButton = 0;
constexpr uint32_t kOfflineBeforeSetupMs = 60000;
constexpr uint32_t kManualSetupMs = 10 * 60000;
constexpr uint32_t kHoldForSetupMs = 3000;
// Resetting happens on release, and not after a very long hold: a serial monitor
// on the USB port can pull the same pin low for as long as it is open.
constexpr uint32_t kHoldForResetMs = 10000;
constexpr uint32_t kHoldTooLongMs = 30000;
constexpr uint32_t kJoinTimeoutMs = 25000;

struct Credentials {
  String ssid;
  String password;
};
enum class Join { kIdle, kRequested, kTrying, kJoined, kFailed };

DNSServer dns;
Credentials active;     // known network
Credentials candidate;  // being tried
Join joinState = Join::kIdle;
uint32_t joinSinceMs = 0;
uint32_t lastOnlineMs = 0;
uint32_t lastRetryMs = 0;
uint32_t ownerSinceMs = 0;  // BOOT button held, 0 = not lately
String token;               // key for /log and /update, made by this board
std::string boardName;
volatile bool setupOpen = false;
volatile bool armed = false;  // see resetArmed()

extern const char kWifiPage[] asm("_binary_web_wifi_html_start");

constexpr char kStatusPage[] = R"html(<!doctype html><meta charset="utf-8">
<meta name="viewport" content="width=device-width"><title>shiftling</title>
<style>body{background:#111;color:#eee;font:22px/1.6 system-ui;padding:16px}pre{font:inherit;white-space:pre-wrap}</style>
<pre id="s">Loading...</pre><script>
const s=document.getElementById('s');
async function tick(){try{const r=await fetch('/status',{signal:AbortSignal.timeout(3000)});s.textContent=await r.text()}
catch{s.textContent='No answer from the ESP32'}setTimeout(tick,700)}tick()</script>)html";

// "Shiftling 514" -> "Shiftling-514", for places that allow no spaces.
std::string dashedName(bool lowerCase) {
  std::string out = boardName;
  for (char& c : out) c = c == ' ' ? '-' : lowerCase ? tolower(c) : c;
  return out;
}

std::string ownName() {
  uint8_t mac[6] = {};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char buf[kMaxNameLength + 1];
  snprintf(buf, sizeof(buf), "Shiftling %X%02X", mac[4] & 0x0F, mac[5]);
  return buf;
}

bool validName(const std::string& name) {
  if (name.empty() || name.size() > kMaxNameLength) return false;
  for (const char c : name) {
    if (!isalnum(static_cast<uint8_t>(c)) && c != ' ' && c != '-') return false;
  }
  return isalnum(static_cast<uint8_t>(name.front())) && isalnum(static_cast<uint8_t>(name.back()));
}

void loadName() {
  Preferences prefs;
  prefs.begin("remote", false);
  if (prefs.isKey("name")) boardName = prefs.getString("name", "").c_str();
  prefs.end();
  if (!validName(boardName)) boardName = ownName();
}

// The name is part of what Bluetooth and Wi-Fi announce, so it needs a restart.
void handleName() {
  if (!requireOwnPage(server)) return;
  const std::string wanted = server.arg("name").c_str();
  if (!wanted.empty() && !validName(wanted)) {
    return server.send(400, "text/plain; charset=utf-8",
                       "Der Name darf 1 bis 13 Zeichen haben: Buchstaben ohne Umlaute, Ziffern, Leerzeichen und "
                       "Bindestrich, am Anfang und Ende kein Leerzeichen oder Bindestrich.");
  }
  Preferences prefs;
  prefs.begin("remote", false);
  if (wanted.empty()) prefs.remove("name");
  else prefs.putString("name", wanted.c_str());
  prefs.end();
  boardName = wanted.empty() ? ownName() : wanted;
  logf("[%lu] NAME is now %s, restarting\n", millis(), boardName.c_str());
  server.send(200, "application/json",
              ("{\"name\":" + jsonString(boardName) + ",\"host\":" + jsonString(dashedName(true)) + "}").c_str());
  delay(500);
  ESP.restart();
}

// Forgets Wi-Fi, name, key, settings and rides, as if just flashed. A stored crash may
// hold parts of the memory, so it goes too. The caller restarts the board.
bool forgetEverything() {
  const esp_err_t result = nvs_flash_erase();
  esp_core_dump_image_erase();
  LittleFS.format();
  logf("[%lu] RESET everything stored is erased: %s\n", millis(), esp_err_to_name(result));
  return result == ESP_OK;
}

void handleReset() {
  if (!requireOwnPage(server)) return;
  if (forgetEverything()) {
    boardName = ownName();
    server.send(200, "application/json", ("{\"setup\":" + jsonString(dashedName(false) + "-Setup") + "}").c_str());
  } else {
    server.send(500, "text/plain; charset=utf-8", "Das Löschen hat nicht geklappt.");
  }
  delay(500);
  ESP.restart();
}

bool authorized() { return token.length() && server.header("X-Token") == token; }

// Somebody held the BOOT button within the last minutes.
bool ownerPresent() { return ownerSinceMs && millis() - ownerSinceMs < kManualSetupMs; }

// Hands out the key for /log and /update. The first caller gets it; after that
// a new one is made only for somebody standing next to the board.
void handlePair() {
  if (!requireOwnPage(server)) return;
  if (token.length() && !ownerPresent()) {
    return server.send(403, "text/plain", "already paired: hold the BOOT button for 3 s, then try again\n");
  }
  char key[33];
  for (int i = 0; i < 4; ++i) snprintf(key + 8 * i, 9, "%08lx", static_cast<unsigned long>(esp_random()));
  token = key;
  Preferences prefs;
  prefs.begin("remote", false);
  prefs.putString("token", token);
  prefs.end();
  logf("[%lu] PAIRED with a new key\n", millis());
  server.send(200, "text/plain", token);
}

void handleLog() {
  if (!authorized()) return server.send(403, "text/plain", "forbidden\n");
  size_t from = strtoul(server.arg("from").c_str(), nullptr, 10);
  xSemaphoreTake(lock, portMAX_DELAY);
  const size_t oldest = totalWritten > kRingSize ? totalWritten - kRingSize : 0;
  // An offset beyond the end means the board rebooted: start over.
  if (from < oldest || from > totalWritten) from = oldest;
  const size_t count = min(totalWritten - from, kMaxChunk);
  for (size_t i = 0; i < count; ++i) chunk[i] = ring[(from + i) % kRingSize];
  xSemaphoreGive(lock);
  server.sendHeader("X-Next", String(from + count));
  server.setContentLength(count);
  server.send(200, "text/plain; charset=utf-8", "");
  if (count) server.sendContent(chunk, count);
}

void handleUpdateData() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    updateAllowed = authorized();
    if (updateAllowed) {
      logf("[%lu] UPDATE receiving\n", millis());
      Update.begin(UPDATE_SIZE_UNKNOWN);
    }
  } else if (!updateAllowed) {
    return;
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    Update.write(upload.buf, upload.currentSize);
  } else if (upload.status == UPLOAD_FILE_END) {
    Update.end(true);
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    updateAllowed = false;
  }
}

void handleUpdateDone() {
  if (!authorized() || !updateAllowed) return server.send(403, "text/plain", "forbidden\n");
  updateAllowed = false;
  if (Update.hasError() || !Update.isFinished()) {
    return server.send(500, "text/plain", String(Update.errorString()) + "\n");
  }
  server.send(200, "text/plain", "ok, rebooting\n");
  delay(500);
  ESP.restart();
}

// ------------------------------------------------------------------- Wi-Fi
// Everything here runs in the web task only, so it needs no locking.

String wifiState() {
  switch (joinState) {
    case Join::kTrying: return "trying";
    case Join::kFailed: return "failed";
    case Join::kJoined: return "joined";
    default: return "idle";
  }
}

void startJoin(const Credentials& network) {
  WiFi.begin(network.ssid.c_str(), network.password.length() ? network.password.c_str() : nullptr);
}

void openSetupNetwork(const char* why) {
  if (setupOpen) return;
  // Searching for the home network hops channels, which would throw phones out
  // of ours: from here on manageWifi() retries, and only while nobody is on.
  WiFi.setAutoReconnect(false);
  if (!wifiConnected()) WiFi.disconnect();
  WiFi.mode(WIFI_AP_STA);
  const bool ok = WiFi.softAP((dashedName(false) + "-Setup").c_str(), kSetupPassword);
  dns.start(53, "*", WiFi.softAPIP());
  setupOpen = true;
  lastRetryMs = millis();
  logf("[%lu] WIFI setup network opened (%s): %s\n", millis(), why, ok ? "ok" : "FAILED");
}

void closeSetupNetwork() {
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.setAutoReconnect(true);
  setupOpen = false;
  logf("[%lu] WIFI setup network closed\n", millis());
}

// New credentials are kept only once they have worked.
void manageJoin() {
  if (joinState == Join::kRequested) {
    if (millis() - joinSinceMs < 500) return;  // let the answer reach the browser
    WiFi.setAutoReconnect(false);
    WiFi.disconnect();
    delay(200);
    startJoin(candidate);
    joinState = Join::kTrying;
    joinSinceMs = millis();
    logf("[%lu] WIFI trying the new network\n", millis());
  } else if (joinState == Join::kTrying && millis() - joinSinceMs > 1500) {
    if (wifiConnected() && WiFi.SSID() == candidate.ssid) {
      active = candidate;
      Preferences prefs;
      prefs.begin("wifi", false);
      prefs.putString("ssid", active.ssid);
      prefs.putString("password", active.password);
      prefs.end();
      joinState = Join::kJoined;
      if (!setupOpen) WiFi.setAutoReconnect(true);
      logf("[%lu] WIFI new network works, saved\n", millis());
    } else if (millis() - joinSinceMs > kJoinTimeoutMs) {
      joinState = Join::kFailed;
      logf("[%lu] WIFI new network failed, keeping the old one\n", millis());
      WiFi.disconnect();
      delay(200);
      if (!setupOpen) WiFi.setAutoReconnect(true);
      if (active.ssid.length()) startJoin(active);
      lastRetryMs = millis();
    }
  }
}

void manageWifi() {
  const uint32_t now = millis();
  const bool connected = wifiConnected();
  if (connected) lastOnlineMs = now;
  manageJoin();
  const bool joining = joinState == Join::kRequested || joinState == Join::kTrying;

  static uint32_t bootHeldSinceMs = 0;
  if (digitalRead(kBootButton) == HIGH) {
    if (armed) {
      forgetEverything();
      delay(200);
      ESP.restart();
    }
    bootHeldSinceMs = 0;
  } else if (!bootHeldSinceMs) {
    bootHeldSinceMs = now;
  } else {
    const uint32_t heldMs = now - bootHeldSinceMs;
    if (heldMs > kHoldForSetupMs) {
      openSetupNetwork("BOOT button");
      ownerSinceMs = now;
    }
    armed = heldMs > kHoldForResetMs && heldMs < kHoldTooLongMs;
  }
  if (!ownerPresent()) ownerSinceMs = 0;

  if (!setupOpen && !joining) {
    if (active.ssid.isEmpty()) openSetupNetwork("no network configured");
    else if (now - lastOnlineMs > kOfflineBeforeSetupMs) openSetupNetwork("home network not reachable");
  }
  if (!setupOpen || joining) return;
  const bool visitors = WiFi.softAPgetStationNum() > 0;
  if (!connected && !visitors && active.ssid.length() && now - lastRetryMs > 30000) {
    lastRetryMs = now;
    startJoin(active);
  }
  static uint32_t idleSinceMs = 0;
  if (!connected || visitors) idleSinceMs = now;
  if (now - idleSinceMs > 60000 && !ownerPresent()) closeSetupNetwork();
}

void handleWifiState() {
  String id = WiFi.macAddress();
  id.replace(":", "");
  // Checksum of the running firmware, so that an update can be verified.
  static const String firmware = ESP.getSketchMD5();
  std::string json = "{\"id\":" + jsonString(id.c_str()) + ",\"firmware\":" + jsonString(firmware.c_str());
  json += ",\"name\":" + jsonString(boardName) + ",\"host\":" + jsonString(dashedName(true));
  json += ",\"connected\":";
  json += wifiConnected() ? "true" : "false";
  json += ",\"ssid\":" + jsonString((wifiConnected() ? WiFi.SSID() : active.ssid).c_str());
  json += ",\"ip\":" + jsonString(wifiConnected() ? WiFi.localIP().toString().c_str() : "");
  json += ",\"rssi\":" + std::to_string(wifiConnected() ? WiFi.RSSI() : 0);
  json += ",\"setup\":";
  json += setupOpen ? "true" : "false";
  json += ",\"state\":" + jsonString(joinState == Join::kRequested ? "trying" : wifiState().c_str()) + "}";
  server.send(200, "application/json", json.c_str());
}

void handleWifiJoin() {
  if (!requireOwnPage(server)) return;
  const String ssid = server.arg("ssid");
  const String password = server.arg("password");
  if (ssid.isEmpty() || ssid.length() > 32) {
    return server.send(400, "text/plain; charset=utf-8", "Bitte ein WLAN auswählen.");
  }
  if (password.length() && (password.length() < 8 || password.length() > 63)) {
    return server.send(400, "text/plain; charset=utf-8", "Das Passwort muss 8 bis 63 Zeichen lang sein.");
  }
  candidate = {ssid, password};
  joinState = Join::kRequested;
  joinSinceMs = millis();
  server.send(202, "text/plain", "ok");
}

void handleWifiScan() {
  int count = WiFi.scanComplete();
  if (server.hasArg("start") && count != WIFI_SCAN_RUNNING) {
    WiFi.scanDelete();
    WiFi.scanNetworks(true);
    count = WIFI_SCAN_RUNNING;
  }
  std::string json = count == WIFI_SCAN_RUNNING ? "{\"scanning\":true" : "{\"scanning\":false";
  json += ",\"networks\":[";
  bool first = true;
  for (int i = 0; i < count; ++i) {
    bool skip = WiFi.SSID(i).isEmpty();
    // The same name from several access points: list the strongest only.
    for (int k = 0; k < count && !skip; ++k) {
      if (k == i || WiFi.SSID(k) != WiFi.SSID(i)) continue;
      skip = WiFi.RSSI(k) > WiFi.RSSI(i) || (WiFi.RSSI(k) == WiFi.RSSI(i) && k < i);
    }
    if (skip) continue;
    if (!first) json += ",";
    first = false;
    json += "{\"ssid\":" + jsonString(WiFi.SSID(i).c_str()) + ",\"rssi\":" + std::to_string(WiFi.RSSI(i)) +
            ",\"open\":" + (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "true" : "false") + "}";
  }
  server.send(200, "application/json", (json + "]}").c_str());
}

// Phones look for a known address when they join a network. Sending them to the
// setup page makes them open it by themselves.
void handleNotFound() {
  if (setupOpen && server.client().localIP() == WiFi.softAPIP()) {
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/wifi");
    return server.send(302, "text/plain", "");
  }
  server.send(404, "text/plain", "not found\n");
}

void loadCredentials() {
  Preferences prefs;
  prefs.begin("wifi", false);
  active = {prefs.getString("ssid", ""), prefs.getString("password", "")};
  prefs.end();
  prefs.begin("remote", false);
  token = prefs.getString("token", "");
  prefs.end();
}

// The most recent crash stays in flash until the next one. The addresses can be
// translated with xtensa-esp32s3-elf-addr2line and the firmware.elf it ran.
void logLastCrash() {
  if (esp_core_dump_image_check() != ESP_OK) return;
  auto* crash = static_cast<esp_core_dump_summary_t*>(calloc(1, sizeof(esp_core_dump_summary_t)));
  if (crash && esp_core_dump_get_summary(crash) == ESP_OK) {
    std::string trace;
    char buf[12];
    for (uint32_t i = 0; i < crash->exc_bt_info.depth && i < 16; ++i) {
      snprintf(buf, sizeof(buf), " %08lx", static_cast<unsigned long>(crash->exc_bt_info.bt[i]));
      trace += buf;
    }
    logf("CRASH stored from an earlier run: task=%.16s cause=%lu pc=%08lx trace=%s elf=%.8s\n", crash->exc_task,
         static_cast<unsigned long>(crash->ex_info.exc_cause), static_cast<unsigned long>(crash->exc_pc),
         trace.c_str(), reinterpret_cast<const char*>(crash->app_elf_sha256));
  }
  free(crash);
}

void webTask(void*) {
  logLastCrash();
  loadCredentials();
  pinMode(kBootButton, INPUT_PULLUP);
  WiFi.persistent(false);  // we store the credentials ourselves
  WiFi.setHostname(dashedName(true).c_str());
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(
      [](arduino_event_id_t, arduino_event_info_t info) {
        const auto reason = static_cast<wifi_err_reason_t>(info.wifi_sta_disconnected.reason);
        logf("[%lu] WIFI join failed or lost: reason=%d %s\n", millis(), reason,
             WiFi.disconnectReasonName(reason));
      },
      ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) { logf("[%lu] WIFI a device joined our setup network\n", millis()); },
               ARDUINO_EVENT_WIFI_AP_STACONNECTED);
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) { logf("[%lu] WIFI a device left our setup network\n", millis()); },
               ARDUINO_EVENT_WIFI_AP_STADISCONNECTED);
  // Several access points can share the name: join the strongest, not the first.
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  // Modem sleep stays on (the default): sharing the radio with BLE needs it.
  if (active.ssid.length()) startJoin(active);

  static const char* headers[] = {"X-Token", "X-Shiftling"};
  server.collectHeaders(headers, 2);
  if (addProgramRoutes) addProgramRoutes(server);
  server.on("/", HTTP_GET, [] { server.send(200, "text/html", kStatusPage); });
  server.on("/status", HTTP_GET, [] {
    server.send(200, "text/plain; charset=utf-8", statusProvider ? statusProvider().c_str() : "no status");
  });
  server.on("/wifi", HTTP_GET, [] { server.send_P(200, "text/html", kWifiPage); });
  server.on("/api/wifi", HTTP_GET, handleWifiState);
  server.on("/api/wifi", HTTP_POST, handleWifiJoin);
  server.on("/api/wifi/scan", HTTP_GET, handleWifiScan);
  server.on("/api/name", HTTP_POST, handleName);
  server.on("/api/reset", HTTP_POST, handleReset);
  server.on("/pair", HTTP_POST, handlePair);
  server.on("/log", HTTP_GET, handleLog);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateData);
  server.onNotFound(handleNotFound);
  server.begin();

  bool wasConnected = false;
  for (;;) {
    manageWifi();
    const bool connected = wifiConnected();
    if (connected != wasConnected) {
      wasConnected = connected;
      if (connected) {
        logf("[%lu] WIFI connected ip=%s rssi=%d\n", millis(), WiFi.localIP().toString().c_str(),
             WiFi.RSSI());
        if (!servicesUp) {
          configTime(0, 0, "pool.ntp.org");  // rides need a date
          MDNS.begin(dashedName(true).c_str());
          MDNS.addService("http", "tcp", 80);
          servicesUp = true;
        }
      } else {
        logf("[%lu] WIFI disconnected\n", millis());
      }
    }
    if (setupOpen) dns.processNextRequest();
    server.handleClient();
    delay(5);
  }
}

}  // namespace

void setStatusProvider(std::string (*provider)()) { statusProvider = provider; }

void setRoutes(void (*addRoutes)(WebServer&)) { addProgramRoutes = addRoutes; }

bool setupNetworkOpen() { return setupOpen; }

bool resetArmed() { return armed; }

const std::string& deviceName() { return boardName; }

bool requireOwnPage(WebServer& request) {
  if (request.header("X-Shiftling").length()) return true;
  request.send(403, "text/plain", "forbidden\n");
  return false;
}

std::string jsonString(const std::string& text) {
  std::string out = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<uint8_t>(c) < 0x20) {
      char buf[8];
      snprintf(buf, sizeof(buf), "\\u%04x", c);
      out += buf;
    } else {
      out += c;
    }
  }
  return out + "\"";
}

bool servicesStarted() { return servicesUp; }

bool wifiConnected() { return WiFi.status() == WL_CONNECTED; }

void logf(const char* format, ...) {
  char stackBuf[256];
  va_list args;
  va_start(args, format);
  va_list copy;
  va_copy(copy, args);
  const int len = vsnprintf(stackBuf, sizeof(stackBuf), format, args);
  va_end(args);
  char* text = stackBuf;
  if (len >= static_cast<int>(sizeof(stackBuf))) {
    text = static_cast<char*>(malloc(len + 1));
    if (text) vsnprintf(text, len + 1, format, copy);
  }
  va_end(copy);
  if (len < 0 || !text) return;

  xSemaphoreTake(lock, portMAX_DELAY);
  Serial.write(reinterpret_cast<const uint8_t*>(text), len);
  if (ring) {
    for (int i = 0; i < len; ++i) ring[(totalWritten + i) % kRingSize] = text[i];
    totalWritten += len;
  }
  xSemaphoreGive(lock);
  if (text != stackBuf) free(text);
}

void begin() {
  lock = xSemaphoreCreateMutex();
  loadName();
  ring = static_cast<char*>(ps_malloc(kRingSize));
  chunk = static_cast<char*>(ps_malloc(kMaxChunk));
  if (!ring || !chunk) {
    Serial.println("PSRAM allocation failed: Wi-Fi log disabled");
    return;
  }
  xTaskCreatePinnedToCore(webTask, "remote", 12288, nullptr, 1, nullptr, 1);
}

}  // namespace remote
