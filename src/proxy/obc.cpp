#include "obc.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <NimBLEDevice.h>
#include <WiFi.h>

#include <string>

#include "../common/remote.h"
#include "bc2.h"

namespace obc {

extern const char kBleServiceUuid[] = "d273f680-d548-419d-b9d1-fa0472345229";

namespace {

constexpr uint16_t kPort = 8089;
constexpr int kMaxApps = 2;

struct Message {
  uint8_t data[1 + 2 * kActionCount];
  uint8_t len;
};

QueueHandle_t outgoing = nullptr;
WiFiServer server(kPort, kMaxApps);
WiFiClient apps[kMaxApps];
bool inUse[kMaxApps] = {};
volatile int appCount = 0;  // over Wi-Fi
App lastApp;
portMUX_TYPE appLock = portMUX_INITIALIZER_UNLOCKED;
NimBLECharacteristic* bleState = nullptr;
constexpr int kMaxBleLinks = 4;
constexpr uint16_t kNoLink = BLE_HS_CONN_HANDLE_NONE;
// Links that listen to the buttons. Only changed from Bluetooth callbacks.
volatile uint16_t bleLinks[kMaxBleLinks] = {kNoLink, kNoLink, kNoLink, kNoLink};

int countBleLinks() {
  int count = 0;
  for (int i = 0; i < kMaxBleLinks; ++i) count += bleLinks[i] != kNoLink;
  return count;
}

// Returns whether anything changed.
bool setBleLink(uint16_t link, bool listening) {
  int slot = -1;
  for (int i = 0; i < kMaxBleLinks; ++i) {
    if (bleLinks[i] == link) {
      if (!listening) bleLinks[i] = kNoLink;
      return !listening;
    }
    if (bleLinks[i] == kNoLink) slot = i;
  }
  if (!listening || slot < 0) return false;
  bleLinks[slot] = link;
  return true;
}

// Only button presses are sent: MyWhoosh 5.7.0 ignored Gear Set, and the
// optional status message is left out while we find out what it reacts to.

// 04, version, length, name, length, version of the app, count, actions
void readAppInfo(const uint8_t* d, int len) {
  if (len < 4 || d[0] != 0x04) return;
  App info;
  int pos = 3 + d[2];
  if (d[2] > 32 || pos >= len) return;
  memcpy(info.name, d + 3, d[2]);
  pos += 1 + d[pos];
  if (pos >= len) return;
  info.actionCount = min<int>(d[pos], min<int>(len - pos - 1, sizeof(info.actions)));
  memcpy(info.actions, d + pos + 1, info.actionCount);
  portENTER_CRITICAL(&appLock);
  lastApp = info;
  portEXIT_CRITICAL(&appLock);
}

// Logs what the app tells us, including which actions it says it supports.
void logMessage(const char* way, const uint8_t* data, int len) {
  std::string raw, text;
  char buf[4];
  for (int i = 0; i < len; ++i) {
    snprintf(buf, sizeof(buf), "%02x ", data[i]);
    raw += buf;
    text += isprint(data[i]) ? static_cast<char>(data[i]) : '.';
  }
  readAppInfo(data, len);
  remote::logf("[%lu] BUTTONS %s app message: %s'%s'\n", millis(), way, raw.c_str(), text.c_str());
}

void logIncoming(WiFiClient& app) {
  uint8_t data[128];
  const int len = app.read(data, sizeof(data));
  if (len > 0) logMessage("Wi-Fi", data, len);
}

class BleStateCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo& info, uint16_t value) override {
    if (!setBleLink(info.getConnHandle(), value != 0)) return;
    remote::logf("[%lu] BUTTONS Bluetooth app %s\n", millis(), value ? "listening" : "gone");
  }
} bleStateCallbacks;

class BleWriteCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo&) override {
    const NimBLEAttValue value = chr->getValue();
    logMessage("Bluetooth", value.data(), value.size());
  }
} bleWriteCallbacks;

void startNetworkService() {

  server.begin();
  server.setNoDelay(true);
  MDNS.addService("openbikecontrol", "tcp", kPort);
  String id = WiFi.macAddress();
  id.replace(":", "");
  id.toLowerCase();
  MDNS.addServiceTxt("openbikecontrol", "tcp", "version", "1");
  MDNS.addServiceTxt("openbikecontrol", "tcp", "id", id.c_str());
  MDNS.addServiceTxt("openbikecontrol", "tcp", "name", remote::deviceName().c_str());
  MDNS.addServiceTxt("openbikecontrol", "tcp", "service-uuids", kBleServiceUuid);
  MDNS.addServiceTxt("openbikecontrol", "tcp", "manufacturer", "DIY");
  MDNS.addServiceTxt("openbikecontrol", "tcp", "model", "Shiftling");
  remote::logf("[%lu] BUTTONS OpenBikeControl ready on port %u\n", millis(), kPort);
}

void serverTask(void*) {
  bool networkUp = false;
  for (;;) {
    // Bluetooth works without any network.
    if (!networkUp && remote::servicesStarted()) {
      startNetworkService();
      networkUp = true;
    }
    int count = 0;
    for (int i = 0; networkUp && i < kMaxApps; ++i) {
      if (inUse[i] && !apps[i].connected()) {
        apps[i].stop();
        inUse[i] = false;
        remote::logf("[%lu] BUTTONS app disconnected\n", millis());
      }
      if (!inUse[i]) {
        WiFiClient incoming = server.available();
        if (incoming) {
          apps[i] = incoming;
          apps[i].setNoDelay(true);
          inUse[i] = true;
          remote::logf("[%lu] BUTTONS app connected from %s\n", millis(),
                       apps[i].remoteIP().toString().c_str());
        }
      }
      if (inUse[i]) {
        ++count;
        if (apps[i].available()) logIncoming(apps[i]);
      }
    }
    appCount = count;

    Message message;
    // Waits briefly for a button, which also paces this loop.
    if (xQueueReceive(outgoing, &message, pdMS_TO_TICKS(10)) == pdTRUE) {
      std::string raw;
      char buf[4];
      for (int k = 0; k < message.len; ++k) {
        snprintf(buf, sizeof(buf), "%02x ", message.data[k]);
        raw += buf;
      }
      for (int i = 0; i < kMaxApps; ++i) {
        if (!inUse[i]) continue;
        const size_t written = apps[i].write(message.data, message.len);
        remote::logf("[%lu] BUTTONS sent %s(%u of %u bytes)\n", millis(), raw.c_str(),
                     static_cast<unsigned>(written), static_cast<unsigned>(message.len));
      }
      if (bleState && countBleLinks() > 0) {
        const bool ok = bleState->notify(message.data, message.len);
        remote::logf("[%lu] BUTTONS sent %sover Bluetooth: %s\n", millis(), raw.c_str(), ok ? "ok" : "FAILED");
      }
    }
  }
}

}  // namespace

void begin() {
  outgoing = xQueueCreate(32, sizeof(Message));
  xTaskCreatePinnedToCore(serverTask, "obc", 6144, nullptr, 2, nullptr, 1);
}

void addBleService(NimBLEServer* bleServer) {
  NimBLEService* service = bleServer->createService(kBleServiceUuid);
  bleState = service->createCharacteristic("d273f681-d548-419d-b9d1-fa0472345229",
                                           NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  const uint8_t nothingPressed[] = {0x01};
  bleState->setValue(nothingPressed, sizeof(nothingPressed));
  bleState->setCallbacks(&bleStateCallbacks);
  // Vibration, which we do not pass on to the Ride, and what the app says about itself.
  for (const char* uuid : {"d273f682-d548-419d-b9d1-fa0472345229", "d273f683-d548-419d-b9d1-fa0472345229"}) {
    service->createCharacteristic(uuid, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR)
        ->setCallbacks(&bleWriteCallbacks);
  }
}

void update(const uint8_t* held, int count) {
  const auto has = [&](uint8_t action) { return count > 0 && memchr(held, action, count) != nullptr; };
  // An app that took us as a steering device gets left and right only that way.
  const bool steering = bc2::update(has(kSteerLeft) || has(kNavLeft), has(kSteerRight) || has(kNavRight));
  static bool last[kActionCount] = {};
  Message message;
  message.data[0] = 0x01;
  message.len = 1;
  for (int i = 0; i < kActionCount; ++i) {
    const uint8_t a = kActions[i];
    const bool sideways = a == kSteerLeft || a == kSteerRight || a == kNavLeft || a == kNavRight;
    const bool now = has(a) && !(steering && sideways);
    if (now == last[i]) continue;
    last[i] = now;
    message.data[message.len++] = a;
    message.data[message.len++] = now ? 0x01 : 0x00;
  }
  if (message.len > 1 && connectedApps() > 0) xQueueSend(outgoing, &message, 0);
}

App app() {
  portENTER_CRITICAL(&appLock);
  const App copy = lastApp;
  portEXIT_CRITICAL(&appLock);
  return connectedApps() > 0 ? copy : App();
}

int connectedApps() { return appCount + countBleLinks(); }

int bluetoothApps() { return countBleLinks(); }

void bleLinkClosed(uint16_t link) {
  if (setBleLink(link, false)) remote::logf("[%lu] BUTTONS Bluetooth app gone\n", millis());
}

}  // namespace obc
