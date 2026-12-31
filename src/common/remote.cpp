#include "remote.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <stdarg.h>

#include "secrets.h"

namespace remote {
namespace {

constexpr size_t kRingSize = 2 * 1024 * 1024;
constexpr size_t kMaxChunk = 16 * 1024;
constexpr char kHostname[] = "roguebike";

char* ring = nullptr;
char* chunk = nullptr;
size_t totalWritten = 0;  // absolute offset of the next byte
SemaphoreHandle_t lock = nullptr;
WebServer server(80);
bool updateAllowed = false;
volatile bool servicesUp = false;
std::string (*statusProvider)() = nullptr;

constexpr char kStatusPage[] = R"html(<!doctype html><meta charset="utf-8">
<meta name="viewport" content="width=device-width"><title>roguebike</title>
<style>body{background:#111;color:#eee;font:22px/1.6 system-ui;padding:16px}pre{font:inherit;white-space:pre-wrap}</style>
<pre id="s">Loading...</pre><script>
const s=document.getElementById('s');
async function tick(){try{const r=await fetch('/status',{signal:AbortSignal.timeout(3000)});s.textContent=await r.text()}
catch{s.textContent='No answer from the ESP32'}setTimeout(tick,700)}tick()</script>)html";

bool authorized() { return server.header("X-Token") == REMOTE_TOKEN; }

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

void wifiTask(void*) {
  WiFi.setHostname(kHostname);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(
      [](arduino_event_id_t, arduino_event_info_t info) {
        const auto reason = static_cast<wifi_err_reason_t>(info.wifi_sta_disconnected.reason);
        logf("[%lu] WIFI join failed or lost: reason=%d %s\n", millis(), reason,
             WiFi.disconnectReasonName(reason));
      },
      ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // Report whether the configured network is visible, without logging names.
  const int networks = WiFi.scanNetworks(false, true);
  int matches = 0;
  for (int i = 0; i < networks; ++i) {
    if (WiFi.SSID(i) != WIFI_SSID) continue;
    matches++;
    logf("WIFI configured network seen: channel=%d rssi=%d auth=%d\n", WiFi.channel(i), WiFi.RSSI(i),
         WiFi.encryptionType(i));
  }
  logf("WIFI scan: %d networks, %d matching the configured name\n", networks, matches);
  WiFi.scanDelete();

  // Several access points can share the name: join the strongest, not the first.
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

  // Modem sleep stays on (the default): sharing the radio with BLE needs it.
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  static const char* headers[] = {"X-Token"};
  server.collectHeaders(headers, 1);
  server.on("/", HTTP_GET, [] { server.send(200, "text/html", kStatusPage); });
  server.on("/status", HTTP_GET, [] {
    server.send(200, "text/plain; charset=utf-8", statusProvider ? statusProvider().c_str() : "no status");
  });
  server.on("/log", HTTP_GET, handleLog);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateData);

  bool wasConnected = false;
  bool started = false;
  for (;;) {
    const bool connected = wifiConnected();
    if (connected != wasConnected) {
      wasConnected = connected;
      if (connected) {
        logf("[%lu] WIFI connected ip=%s rssi=%d\n", millis(), WiFi.localIP().toString().c_str(),
             WiFi.RSSI());
        if (!started) {
          MDNS.begin(kHostname);
          MDNS.addService("http", "tcp", 80);
          server.begin();
          started = true;
          servicesUp = true;
        }
      } else {
        logf("[%lu] WIFI disconnected\n", millis());
      }
    }
    if (started) server.handleClient();
    delay(5);
  }
}

}  // namespace

void setStatusProvider(std::string (*provider)()) { statusProvider = provider; }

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
  ring = static_cast<char*>(ps_malloc(kRingSize));
  chunk = static_cast<char*>(ps_malloc(kMaxChunk));
  if (!ring || !chunk) {
    Serial.println("PSRAM allocation failed: Wi-Fi log disabled");
    return;
  }
  if (strlen(WIFI_SSID) == 0) {
    logf("WIFI not configured (include/secrets.h)\n");
    return;
  }
  xTaskCreatePinnedToCore(wifiTask, "remote", 8192, nullptr, 1, nullptr, 1);
}

}  // namespace remote
