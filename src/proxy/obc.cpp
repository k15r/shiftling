#include "obc.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <WiFi.h>

#include <string>

#include "../common/remote.h"

namespace obc {
namespace {

constexpr uint16_t kPort = 8089;
constexpr int kMaxApps = 2;
constexpr uint32_t kStatusIntervalMs = 30000;
constexpr uint8_t kActions[] = {kUp, kDown, kSelect, kBack, kMenu, kCamera, kSteerLeft, kSteerRight};
constexpr int kActionCount = sizeof(kActions);

struct Message {
  uint8_t data[1 + 2 * kActionCount];
  uint8_t len;
};

QueueHandle_t outgoing = nullptr;
WiFiServer server(kPort, kMaxApps);
WiFiClient apps[kMaxApps];
bool inUse[kMaxApps] = {};
volatile int appCount = 0;
volatile int currentGear = 0;
volatile int batteryPercent = -1;
int gearSent[kMaxApps] = {};
uint32_t connectedAtMs[kMaxApps] = {};

void sendStatus(WiFiClient& app) {
  const int battery = batteryPercent;
  const uint8_t status[] = {0x02, static_cast<uint8_t>(battery < 0 ? 0xFF : battery), 0x01};
  app.write(status, sizeof(status));
}

// Logs what the app tells us, including which actions it says it supports.
void logIncoming(WiFiClient& app) {
  uint8_t data[128];
  const int len = app.read(data, sizeof(data));
  if (len <= 0) return;
  std::string raw, text;
  char buf[4];
  for (int i = 0; i < len; ++i) {
    snprintf(buf, sizeof(buf), "%02x ", data[i]);
    raw += buf;
    text += isprint(data[i]) ? static_cast<char>(data[i]) : '.';
  }
  remote::logf("[%lu] BUTTONS app message: %s'%s'\n", millis(), raw.c_str(), text.c_str());
}

void serverTask(void*) {
  while (!remote::servicesStarted()) delay(200);
  server.begin();
  server.setNoDelay(true);
  MDNS.addService("openbikecontrol", "tcp", kPort);
  String id = WiFi.macAddress();
  id.replace(":", "");
  id.toLowerCase();
  MDNS.addServiceTxt("openbikecontrol", "tcp", "version", "1");
  MDNS.addServiceTxt("openbikecontrol", "tcp", "id", id.c_str());
  MDNS.addServiceTxt("openbikecontrol", "tcp", "name", "RogueBike");
  MDNS.addServiceTxt("openbikecontrol", "tcp", "service-uuids", "d273f680-d548-419d-b9d1-fa0472345229");
  MDNS.addServiceTxt("openbikecontrol", "tcp", "manufacturer", "DIY");
  MDNS.addServiceTxt("openbikecontrol", "tcp", "model", "RogueBike");
  remote::logf("[%lu] BUTTONS OpenBikeControl ready on port %u\n", millis(), kPort);

  uint32_t lastStatusMs = millis();
  for (;;) {
    int count = 0;
    for (int i = 0; i < kMaxApps; ++i) {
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
          gearSent[i] = 0;
          connectedAtMs[i] = millis();
          remote::logf("[%lu] BUTTONS app connected from %s\n", millis(),
                       apps[i].remoteIP().toString().c_str());
          sendStatus(apps[i]);
        }
      }
      if (inUse[i]) {
        ++count;
        if (apps[i].available()) logIncoming(apps[i]);
        // Gear Set (0x03) carries the gear number + 1. Give a new app a moment
        // to introduce itself first.
        const int gear = currentGear;
        if (gear > 0 && gear != gearSent[i] && millis() - connectedAtMs[i] > 1500) {
          const uint8_t message[] = {0x01, 0x03, static_cast<uint8_t>(gear + 1)};
          apps[i].write(message, sizeof(message));
          gearSent[i] = gear;
        }
      }
    }
    appCount = count;

    Message message;
    // Waits briefly for a button, which also paces this loop.
    if (xQueueReceive(outgoing, &message, pdMS_TO_TICKS(10)) == pdTRUE) {
      for (int i = 0; i < kMaxApps; ++i) {
        if (inUse[i]) apps[i].write(message.data, message.len);
      }
    }
    if (millis() - lastStatusMs >= kStatusIntervalMs) {
      lastStatusMs = millis();
      for (int i = 0; i < kMaxApps; ++i) {
        if (inUse[i]) sendStatus(apps[i]);
      }
    }
  }
}

}  // namespace

void begin() {
  outgoing = xQueueCreate(32, sizeof(Message));
  xTaskCreatePinnedToCore(serverTask, "obc", 6144, nullptr, 2, nullptr, 1);
}

void update(bool up, bool down, bool select, bool back, bool menu, bool camera, bool steerLeft, bool steerRight) {
  static bool last[kActionCount] = {};
  const bool now[kActionCount] = {up, down, select, back, menu, camera, steerLeft, steerRight};
  Message message;
  message.data[0] = 0x01;
  message.len = 1;
  for (int i = 0; i < kActionCount; ++i) {
    if (now[i] == last[i]) continue;
    last[i] = now[i];
    message.data[message.len++] = kActions[i];
    message.data[message.len++] = now[i] ? 0x01 : 0x00;
  }
  if (message.len > 1 && appCount > 0) xQueueSend(outgoing, &message, 0);
}

void setGear(int gear) { currentGear = gear; }

void setBattery(int percent) { batteryPercent = percent; }

int connectedApps() { return appCount; }

}  // namespace obc
