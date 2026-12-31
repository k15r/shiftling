// Phase 0 hardware probe.
//
// Connects to the KICKR and the left Zwift Ride controller, dumps their GATT
// tables and logs notifications over USB serial (115200 baud) and Wi-Fi.
//
// With SHIFT_TEST it also sends a flat road and a small range of virtual gears to
// the KICKR, driven by the shift buttons.
//
// Without it: READ-ONLY for the trainer. Apart from enabling notifications, nothing is ever
// written to it. The Ride gets only its "RideOn" greeting, without which it
// does not report buttons.
#include <Arduino.h>
#include <NimBLEDevice.h>

#include <map>
#include <string>

#include "../common/remote.h"
#include "zwift_ride.h"
#include "zwift_trainer.h"

#ifndef SHIFT_TEST
#define SHIFT_TEST 0
#endif

namespace {

struct Peer {
  explicit Peer(const char* t) : tag(t) {}
  const char* tag;
  NimBLEClient* client = nullptr;
  NimBLEAddress address;
  volatile bool found = false;
  volatile bool connected = false;
  volatile bool ready = false;  // connected, subscribed and greeted
  volatile uint32_t notifications = 0;
  // Remembered from discovery: looking it up again takes seconds over the air.
  NimBLERemoteCharacteristic* zwiftControl = nullptr;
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
    peer.ready = false;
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

// Shifting test. Buttons are counted in the Bluetooth callback and sent from
// loop(). The gears are a deliberately small part of Zwift's 0.75 to 5.49.
constexpr uint32_t kGears[] = {18000, 19500, 21000, 22500, 24286, 26000, 28000, 30000, 32000};
constexpr int kGearCount = sizeof(kGears) / sizeof(kGears[0]);
constexpr int kMiddleGear = 4;
constexpr uint32_t kHarderMask = 0x4000 | 0x1000 | 0x2000;  // POWERUP_R, SHIFT_*_R
constexpr uint32_t kEasierMask = 0x0400 | 0x0100 | 0x0200;  // POWERUP_L, SHIFT_*_L
constexpr uint32_t kResetMask = 0x0020;                     // B
volatile int gear = kMiddleGear;
volatile bool shiftingActive = false;

void onButtonsPressed(uint32_t newlyPressed) {
  if (!SHIFT_TEST || !shiftingActive) return;
  if (newlyPressed & kHarderMask) gear = min<int>(int(gear) + 1, kGearCount - 1);
  if (newlyPressed & kEasierMask) gear = max<int>(int(gear) - 1, 0);
  if (newlyPressed & kResetMask) gear = kMiddleGear;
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
  onButtonsPressed(pressed & ~lastPressed);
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
  const bool zwiftMessage = uuid == NimBLEUUID("00000002-19ca-4651-86e5-fa29dcdd09d1");
  if ((&peer == &ride || zwiftMessage) && len) key += static_cast<char>(data[0]);
  if (rawLogged[key]++ < kRawSamplesPerCharacteristic) {
    remote::logf("[%lu] %s %s %s: %s\n", millis(), peer.tag, isNotify ? "NOTIFY" : "INDICATE",
                  uuid.toString().c_str(), hex(data, len).c_str());
  }

  if (&peer == &ride) decodeRide(data, len);
  else if (uuid == NimBLEUUID(static_cast<uint16_t>(0x2A63))) decodeCyclingPower(data, len);
  else if (uuid == NimBLEUUID(static_cast<uint16_t>(0x2AD2))) decodeIndoorBikeData(data, len);
}

void dumpAndSubscribe(Peer& peer) {
  const NimBLEUUID zwiftControl("00000003-19ca-4651-86e5-fa29dcdd09d1");
  peer.zwiftControl = nullptr;
  remote::logf("==== %s GATT table, mtu=%d ====\n", peer.tag, peer.client->getMTU());
  for (auto* svc : peer.client->getServices(true)) {
    remote::logf("SERVICE %s\n", svc->getUUID().toString().c_str());
    for (auto* chr : svc->getCharacteristics(true)) {
      if (chr->getUUID() == zwiftControl) peer.zwiftControl = chr;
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

bool sendZwift(Peer& peer, const char* what, const uint8_t* data, size_t len) {
  auto* chr = peer.connected ? peer.zwiftControl : nullptr;
  const bool ok = chr && chr->writeValue(data, len, chr->canWrite());
  remote::logf("[%lu] %s SEND %s: %s%s\n", millis(), peer.tag, what, hex(data, len).c_str(),
               ok ? "ok" : "FAILED");
  return ok;
}

bool greet(Peer& peer) {
  return sendZwift(peer, "greeting", reinterpret_cast<const uint8_t*>("RideOn"), 6);
}

// Runs from loop(). Starts once both devices are ready and stops sending as
// soon as either one is lost.
void runShiftTest() {
  static int sentGear = -1;
  if (!trainer.ready || !ride.ready) {
    if (shiftingActive) remote::logf("[%lu] SHIFT stopped: device lost\n", millis());
    shiftingActive = false;
    return;
  }
  uint8_t command[zwift_trainer::kMaxCommand];
  if (!shiftingActive) {
    static uint32_t lastTryMs = 0;
    if (lastTryMs && millis() - lastTryMs < 5000) return;
    lastTryMs = millis();
    if (!greet(trainer)) return;
    delay(500);
    if (!sendZwift(trainer, "flat road", command, zwift_trainer::encodeSimulation(command, 0))) return;
    delay(200);
    gear = kMiddleGear;
    sentGear = -1;
    shiftingActive = true;
  }
  const int wanted = gear;
  if (wanted != sentGear &&
      sendZwift(trainer, "gear", command, zwift_trainer::encodeGear(command, kGears[wanted]))) {
    sentGear = wanted;
    remote::logf("[%lu] SHIFT gear %d/%d ratio %.2f (power=%dW cadence=%.1f)\n", millis(), wanted + 1,
                 kGearCount, kGears[wanted] / 10000.0, int(lastPowerW), float(lastCadenceRpm));
  }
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
  if (&peer == &ride && peer.connected) greet(peer);
  peer.ready = peer.connected;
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
  char gearText[48] = "shifting off";
  if (shiftingActive) {
    snprintf(gearText, sizeof(gearText), "%d of %d (ratio %.2f)", int(gear) + 1, kGearCount,
             kGears[gear] / 10000.0);
  }
  char buf[320];
  std::string buttons;
  for (const auto& b : zwift_ride::kButtons) {
    if (lastPress & b.mask) buttons += std::string(b.name) + " ";
  }
  snprintf(buf, sizeof(buf),
           "KICKR: %s (drops: %lu)\nZwift Ride: %s (drops: %lu)\n\nPower: %d W\nCadence: %.0f rpm\n"
           "Gear: %s\nLast button: %s\nPaddles: left %d, right %d (furthest: %d, %d)\n\nRunning for %lu s",
           trainer.connected ? "connected" : "searching...",
           static_cast<unsigned long>(trainer.disconnects), ride.connected ? "connected" : "searching...",
           static_cast<unsigned long>(ride.disconnects), max(power, 0), max(cadence, 0.0f),
           gearText, buttons.empty() ? "none yet" : buttons.c_str(), paddle[0], paddle[1], paddlePeak[0],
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
  remote::logf("\nroguebike %s | psram=%u heap=%u\n",
               SHIFT_TEST ? "SHIFT TEST" : "probe (read-only)", ESP.getPsramSize(), ESP.getFreeHeap());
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

  if (SHIFT_TEST) runShiftTest();

  static uint32_t lastStatusMs = 0;
  if (millis() - lastStatusMs >= (SHIFT_TEST ? 500 : 2000)) {
    lastStatusMs = millis();
    remote::logf("[%lu] STATUS gear=%d power=%dW cadence=%.1frpm", millis(), shiftingActive ? gear + 1 : 0,
                 lastPowerW, lastCadenceRpm);
    printStatus(trainer);
    printStatus(ride);
    remote::logf(" | adverts=%lu heap=%u\n", static_cast<unsigned long>(advertisementsSeen), ESP.getFreeHeap());
  }
  delay(20);
}
