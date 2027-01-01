#include "bc2.h"

#include <Arduino.h>
#include <NimBLEDevice.h>

#include "../common/remote.h"

namespace bc2 {

// The Nordic UART service.
extern const char kServiceUuid[] = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";

namespace {

constexpr uint16_t kNoLink = BLE_HS_CONN_HANDLE_NONE;
constexpr uint8_t kReleased = 0x03;
constexpr uint8_t kLongPress = 0x04;
constexpr uint8_t kLongReleased = 0x05;

NimBLECharacteristic* tx = nullptr;
volatile uint16_t appLink = kNoLink;
volatile bool greet = false;
uint8_t state[2] = {kReleased, kReleased};  // plus (right), minus (left)
uint8_t counter[2] = {};                    // counts every press and release

// Layout as seen in captures of a real BC2: marker, type, payload length,
// states, counters, battery, 0, then length + payload as a 16 bit sum.
void send() {
  uint8_t frame[14] = {0xFE, 0xEF, 0xFF, 0xEE, 0x02, 0x06, state[0], state[1], counter[0], counter[1], 100, 0x00};
  uint16_t sum = 0;
  for (int i = 5; i < 12; ++i) sum += frame[i];
  frame[12] = sum >> 8;
  frame[13] = sum & 0xFF;
  const bool ok = tx->notify(frame, sizeof(frame));
  remote::logf("[%lu] BC2 sent plus=%d minus=%d: %s\n", millis(), state[0], state[1], ok ? "ok" : "FAILED");
}

class TxCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo& info, uint16_t value) override {
    if (!value) return linkClosed(info.getConnHandle());
    appLink = info.getConnHandle();
    greet = true;
    remote::logf("[%lu] BC2 app listening\n", millis());
  }
} txCallbacks;

class RxCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo&) override {
    const NimBLEAttValue value = chr->getValue();
    std::string raw;
    char buf[4];
    for (size_t i = 0; i < value.size(); ++i) {
      snprintf(buf, sizeof(buf), "%02x ", value.data()[i]);
      raw += buf;
    }
    remote::logf("[%lu] BC2 app message: %s\n", millis(), raw.c_str());
  }
} rxCallbacks;

}  // namespace

void addService(NimBLEServer* server) {
  NimBLEService* service = server->createService(kServiceUuid);
  tx = service->createCharacteristic("6e400003-b5a3-f393-e0a9-e50e24dcca9e", NIMBLE_PROPERTY::NOTIFY);
  tx->setCallbacks(&txCallbacks);
  service->createCharacteristic("6e400002-b5a3-f393-e0a9-e50e24dcca9e",
                                NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR)
      ->setCallbacks(&rxCallbacks);
}

void loop() {
  if (!greet) return;
  greet = false;
  if (listening()) send();
}

bool update(bool left, bool right) {
  if (!listening()) return false;
  const bool pressed[2] = {right, left};
  for (int i = 0; i < 2; ++i) {
    if (pressed[i] == (state[i] == kLongPress)) continue;
    state[i] = pressed[i] ? kLongPress : kLongReleased;
    ++counter[i];
    send();
  }
  return true;
}

bool listening() { return appLink != kNoLink; }

void linkClosed(uint16_t link) {
  if (link != appLink) return;
  appLink = kNoLink;
  state[0] = state[1] = kReleased;
  remote::logf("[%lu] BC2 app gone\n", millis());
}

}  // namespace bc2
