// Phase 0 hardware probe.
//
// Connects to the KICKR and the left Zwift Ride controller, dumps their GATT
// tables and logs notifications over USB serial (115200 baud) and Wi-Fi.
//
// READ-ONLY for the trainer: apart from enabling notifications, nothing is ever
// written to it. The Ride gets only its "RideOn" greeting, without which it
// does not report buttons.
#include <Arduino.h>
#include <NimBLEDevice.h>

#include <map>
#include <string>

#include "../common/remote.h"
#include "zwift_ride.h"

namespace {

struct Peer {
  explicit Peer(const char* t) : tag(t) {}
  const char* tag;
  NimBLEClient* client = nullptr;
  NimBLEAddress address;
  volatile bool found = false;
  volatile bool connected = false;
  volatile uint32_t notifications = 0;
  uint32_t connectedAtMs = 0;
  uint32_t disconnects = 0;
};

Peer trainer{"KICKR"};
Peer ride{"RIDE"};

volatile uint32_t advertisementsSeen = 0;  // shows that scanning itself works
volatile int lastPowerW = -1;
volatile float lastCadenceRpm = -1;
volatile uint32_t lastPressed = 0;
volatile uint32_t lastPress = 0;  // most recent non-empty button state
volatile uint32_t lastPressMs = 0;
volatile int paddle[zwift_ride::kAnalogCount] = {};
volatile int paddlePeak[zwift_ride::kAnalogCount] = {};
int paddleLogged[zwift_ride::kAnalogCount] = {};
std::map<std::string, uint32_t> rawLogged;  // touched only by the NimBLE host task

constexpr uint32_t kRawSamplesPerCharacteristic = 5;

std::string hex(const uint8_t* data, size_t len) {
  std::string out;
  char buf[4];
  for (size_t i = 0; i < len; ++i) {
    snprintf(buf, sizeof(buf), "%02x ", data[i]);
    out += buf;
  }
  return out;
}

uint16_t u16(const uint8_t* p) { return p[0] | (p[1] << 8); }

class ClientCallbacks : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient* client, int reason) override {
    Peer& peer = client == trainer.client ? trainer : ride;
    if (peer.connected) peer.disconnects++;
    peer.connected = false;
    peer.found = false;
    remote::logf("[%lu] %s DISCONNECTED reason=%d\n", millis(), peer.tag, reason);
  }
} clientCallbacks;

class ScanCallbacks : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* dev) override {
    advertisementsSeen = advertisementsSeen + 1;
    const std::string name = dev->getName();
    const std::string mfg = dev->getManufacturerData();
    const bool isZwift = mfg.size() >= 3 &&
                         u16(reinterpret_cast<const uint8_t*>(mfg.data())) == zwift_ride::kManufacturerId;
    const bool isRideLeft = isZwift && static_cast<uint8_t>(mfg[2]) == zwift_ride::kDeviceIdLeft;
    const bool isKickr = name.find("KICKR") != std::string::npos;

    if (isZwift || isKickr) {
      remote::logf("[%lu] SCAN %s name='%s' rssi=%d mfg=%s\n", millis(),
                    dev->getAddress().toString().c_str(), name.c_str(), dev->getRSSI(),
                    hex(reinterpret_cast<const uint8_t*>(mfg.data()), mfg.size()).c_str());
      for (int i = 0; i < dev->getServiceUUIDCount(); ++i) {
        remote::logf("    advertises %s\n", dev->getServiceUUID(i).toString().c_str());
      }
    }
    Peer* peer = isKickr ? &trainer : isRideLeft ? &ride : nullptr;
    if (peer && !peer->connected && !peer->found) {
      peer->address = dev->getAddress();
      peer->found = true;
    }
  }
} scanCallbacks;

// Cycling Power Measurement: flags u16, instantaneous power s16.
void decodeCyclingPower(const uint8_t* d, size_t len) {
  if (len >= 4) lastPowerW = static_cast<int16_t>(u16(d + 2));
}

// FTMS Indoor Bike Data: optional fields in order; cadence has 0.5 rpm units.
void decodeIndoorBikeData(const uint8_t* d, size_t len) {
  if (len < 2) return;
  const uint16_t flags = u16(d);
  size_t pos = 2;
  if (!(flags & 0x0001)) pos += 2;  // instantaneous speed (bit 0 inverted)
  if (flags & 0x0002) pos += 2;     // average speed
  if ((flags & 0x0004) && pos + 2 <= len) lastCadenceRpm = u16(d + pos) * 0.5f;
}

void decodeRide(const uint8_t* d, size_t len) {
  zwift_ride::Keypad keypad;
  if (!zwift_ride::parseKeypad(d, len, keypad)) return;
  bool moved = false;
  for (int i = 0; i < zwift_ride::kAnalogCount; ++i) {
    const int value = keypad.analog[i];
    paddle[i] = value;
    if (abs(value) > abs(paddlePeak[i])) paddlePeak[i] = value;
    if (abs(value - paddleLogged[i]) >= 10 || (value == 0 && paddleLogged[i] != 0)) {
      paddleLogged[i] = value;
      moved = true;
    }
  }
  if (moved) {
    remote::logf("[%lu] RIDE PADDLES %d %d %d %d\n", millis(), keypad.analog[0], keypad.analog[1],
                 keypad.analog[2], keypad.analog[3]);
  }
  const uint32_t pressed = keypad.pressed;
  if (pressed == lastPressed) return;
  lastPressed = pressed;
  if (pressed) {
    lastPress = pressed;
    lastPressMs = millis();
  }
  remote::logf("[%lu] RIDE BUTTONS", millis());
  uint32_t known = 0;
  for (const auto& b : zwift_ride::kButtons) {
    known |= b.mask;
    if (pressed & b.mask) remote::logf(" %s", b.name);
  }
  if (!pressed) remote::logf(" (released)");
  if (pressed & ~known) remote::logf(" unknown=%08lx", static_cast<unsigned long>(pressed & ~known));
  remote::logf("  raw=%s\n", hex(d, len).c_str());
}

void onNotify(NimBLERemoteCharacteristic* chr, uint8_t* data, size_t len, bool isNotify) {
  Peer& peer = chr->getClient() == trainer.client ? trainer : ride;
  peer.notifications = peer.notifications + 1;
  const NimBLEUUID uuid = chr->getUUID();

  // The Ride also gets a sample budget per message type, so idle messages
  // cannot use up the samples before a button is pressed.
  std::string key = std::string(peer.tag) + uuid.toString();
  if (&peer == &ride && len) key += static_cast<char>(data[0]);
  if (rawLogged[key]++ < kRawSamplesPerCharacteristic) {
    remote::logf("[%lu] %s %s %s: %s\n", millis(), peer.tag, isNotify ? "NOTIFY" : "INDICATE",
                  uuid.toString().c_str(), hex(data, len).c_str());
  }

  if (&peer == &ride) decodeRide(data, len);
  else if (uuid == NimBLEUUID(static_cast<uint16_t>(0x2A63))) decodeCyclingPower(data, len);
  else if (uuid == NimBLEUUID(static_cast<uint16_t>(0x2AD2))) decodeIndoorBikeData(data, len);
}

void dumpAndSubscribe(Peer& peer) {
  remote::logf("==== %s GATT table, mtu=%d ====\n", peer.tag, peer.client->getMTU());
  for (auto* svc : peer.client->getServices(true)) {
    remote::logf("SERVICE %s\n", svc->getUUID().toString().c_str());
    for (auto* chr : svc->getCharacteristics(true)) {
      remote::logf("  CHAR %s [%s%s%s%s%s]\n", chr->getUUID().toString().c_str(),
                    chr->canRead() ? "read " : "", chr->canWrite() ? "write " : "",
                    chr->canWriteNoResponse() ? "writeNR " : "", chr->canNotify() ? "notify " : "",
                    chr->canIndicate() ? "indicate " : "");
      if (chr->canRead()) {
        const NimBLEAttValue value = chr->readValue();
        std::string text;
        for (size_t i = 0; i < value.size(); ++i) {
          text += isprint(value.data()[i]) ? static_cast<char>(value.data()[i]) : '.';
        }
        remote::logf("       value: %s'%s'\n", hex(value.data(), value.size()).c_str(), text.c_str());
      }
      if (chr->canNotify() || chr->canIndicate()) {
        const bool ok = chr->subscribe(chr->canNotify(), onNotify);
        remote::logf("       subscribe: %s\n", ok ? "ok" : "FAILED");
      }
    }
  }
  remote::logf("==== end %s ====\n", peer.tag);
}

void greetRide() {
  const NimBLEUUID controlPoint("00000003-19ca-4651-86e5-fa29dcdd09d1");
  for (auto* svc : ride.client->getServices(false)) {
    if (auto* chr = svc->getCharacteristic(controlPoint)) {
      const bool ok = chr->writeValue(reinterpret_cast<const uint8_t*>("RideOn"), 6, chr->canWrite());
      remote::logf("RIDE greeting on service %s: %s\n", svc->getUUID().toString().c_str(),
                    ok ? "sent" : "FAILED");
      return;
    }
  }
  remote::logf("RIDE greeting: control characteristic not found\n");
}

void connectPeer(Peer& peer) {
  remote::logf("[%lu] %s connecting to %s\n", millis(), peer.tag, peer.address.toString().c_str());
  if (!peer.client) {
    peer.client = NimBLEDevice::createClient();
    peer.client->setClientCallbacks(&clientCallbacks, false);
    peer.client->setConnectTimeout(5000);
  }
  // The Ride only advertises for a short while, so retry at once instead of
  // waiting to see it again.
  constexpr int kAttempts = 5;
  bool ok = false;
  for (int attempt = 1; attempt <= kAttempts && !ok; ++attempt) {
    const uint32_t startedMs = millis();
    ok = peer.client->connect(peer.address);
    if (ok) break;
    const int err = peer.client->getLastError();
    remote::logf("[%lu] %s connect attempt %d FAILED after %lu ms err=%d %s\n", millis(), peer.tag, attempt,
                 millis() - startedMs, err, NimBLEUtils::returnCodeToString(err));
    peer.client->cancelConnect();
    delay(300);
  }
  if (!ok) {
    peer.found = false;
    return;
  }
  remote::logf("[%lu] %s connected\n", millis(), peer.tag);
  peer.connected = true;
  peer.connectedAtMs = millis();
  dumpAndSubscribe(peer);
  if (&peer == &ride && peer.connected) greetRide();
}

void printStatus(const Peer& peer) {
  remote::logf(" | %s %s up=%lus notif=%lu drops=%lu", peer.tag, peer.connected ? "OK" : "--",
                peer.connected ? (millis() - peer.connectedAtMs) / 1000 : 0UL,
                static_cast<unsigned long>(peer.notifications),
                static_cast<unsigned long>(peer.disconnects));
}

std::string statusText() {
  const int power = lastPowerW;
  const float cadence = lastCadenceRpm;
  char buf[320];
  std::string buttons;
  for (const auto& b : zwift_ride::kButtons) {
    if (lastPress & b.mask) buttons += std::string(b.name) + " ";
  }
  snprintf(buf, sizeof(buf),
           "KICKR: %s (drops: %lu)\nZwift Ride: %s (drops: %lu)\n\nPower: %d W\nCadence: %.0f rpm\n"
           "Last button: %s\nPaddles: left %d, right %d (furthest: %d, %d)\n\nRunning for %lu s",
           trainer.connected ? "connected" : "searching...",
           static_cast<unsigned long>(trainer.disconnects), ride.connected ? "connected" : "searching...",
           static_cast<unsigned long>(ride.disconnects), max(power, 0), max(cadence, 0.0f),
           buttons.empty() ? "none yet" : buttons.c_str(), paddle[0], paddle[1], paddlePeak[0],
           paddlePeak[1], millis() / 1000);
  return buf;
}

// RGB light: red = nothing connected, blue = KICKR, purple = Ride, green = both,
// white flash = button press, blinking = no Wi-Fi. The pin depends on the board
// revision (48 or 38), so both are driven.
void ledTask(void*) {
  for (;;) {
    uint8_t r = 0, g = 0, b = 0;
    if (trainer.connected && ride.connected) g = 30;
    else if (trainer.connected) b = 40;
    else if (ride.connected) r = 25, b = 25;
    else r = 30;
    if (lastPressMs && millis() - lastPressMs < 200) r = g = b = 60;
    if (!remote::wifiConnected() && (millis() / 400) % 2) r = g = b = 0;
    neopixelWrite(48, r, g, b);
    neopixelWrite(38, r, g, b);
    delay(50);
  }
}

}  // namespace

void setup() {
  Serial.setTxBufferSize(4096);
  Serial.begin(115200);
  delay(300);
  remote::setStatusProvider(statusText);
  remote::begin();
  xTaskCreate(ledTask, "led", 3072, nullptr, 1, nullptr);
  remote::logf("\nroguebike probe (read-only) | psram=%u heap=%u\n", ESP.getPsramSize(), ESP.getFreeHeap());
  NimBLEDevice::init("roguebike-probe");
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCallbacks, false);
  scan->setActiveScan(true);
}

void loop() {
  NimBLEScan* scan = NimBLEDevice::getScan();
  for (Peer* peer : {&ride, &trainer}) {
    if (peer->found && !peer->connected) {
      scan->stop();
      connectPeer(*peer);
    }
  }
  if ((!trainer.connected || !ride.connected) && !scan->isScanning()) {
    scan->start(5000, false, true);
  }

  static uint32_t lastStatusMs = 0;
  if (millis() - lastStatusMs >= 2000) {
    lastStatusMs = millis();
    remote::logf("[%lu] STATUS power=%dW cadence=%.1frpm", millis(), lastPowerW, lastCadenceRpm);
    printStatus(trainer);
    printStatus(ride);
    remote::logf(" | adverts=%lu heap=%u\n", static_cast<unsigned long>(advertisementsSeen), ESP.getFreeHeap());
  }
  delay(20);
}
