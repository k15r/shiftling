// Virtual shifting proxy for training apps such as MyWhoosh.
//
//   Zwift Ride --BLE--> ESP32 <--BLE--> KICKR CORE 2
//                         ^
//                         BLE, as FTMS trainer "Shiftling ..."
//                         v
//                     training app
//
// Power, cadence and speed pass from the KICKR to the app unchanged. The app's
// road grade and the rider's gear go to the KICKR, which applies them itself
// using its native Zwift virtual shifting. ERG (target power) is not supported.
#include <Arduino.h>
#include <NimBLEDevice.h>

#include <string>

#include "../common/remote.h"
#include "auto_shift.h"
#include "key_press.h"
#include "bc2.h"
#include "obc.h"
#include "ride_log.h"
#include "ride_store.h"
#include "settings.h"
#include "zwift_ride.h"
#include "zwift_trainer.h"

namespace {


// Grade limits in 0.01 %, whatever the app asks for.
constexpr int kMinGrade = -1000;
constexpr int kMaxGrade = 1500;
constexpr uint32_t kMinSendIntervalMs = 200;
constexpr int kBikeKg = 8;

const NimBLEUUID kFtms(static_cast<uint16_t>(0x1826));
const NimBLEUUID kFtmsFeature(static_cast<uint16_t>(0x2ACC));
const NimBLEUUID kIndoorBikeData(static_cast<uint16_t>(0x2AD2));
const NimBLEUUID kFtmsControl(static_cast<uint16_t>(0x2AD9));
const NimBLEUUID kFtmsStatus(static_cast<uint16_t>(0x2ADA));
const NimBLEUUID kCyclingPower(static_cast<uint16_t>(0x1818));
const NimBLEUUID kPowerMeasurement(static_cast<uint16_t>(0x2A63));
const NimBLEUUID kPowerFeature(static_cast<uint16_t>(0x2A65));
const NimBLEUUID kSensorLocation(static_cast<uint16_t>(0x2A5D));
const NimBLEUUID kDeviceInfo(static_cast<uint16_t>(0x180A));
const NimBLEUUID kBattery(static_cast<uint16_t>(0x180F));
const NimBLEUUID kBatteryLevel(static_cast<uint16_t>(0x2A19));
const NimBLEUUID kZwiftNew(static_cast<uint16_t>(0xFC82));
const NimBLEUUID kZwiftOld("00000001-19ca-4651-86e5-fa29dcdd09d1");
const NimBLEUUID kZwiftNotify("00000002-19ca-4651-86e5-fa29dcdd09d1");
const NimBLEUUID kZwiftControl("00000003-19ca-4651-86e5-fa29dcdd09d1");
const NimBLEUUID kZwiftReply("00000004-19ca-4651-86e5-fa29dcdd09d1");

struct Peer {
  explicit Peer(const char* t) : tag(t) {}
  const char* tag;
  NimBLEClient* client = nullptr;
  NimBLEAddress address;
  NimBLERemoteCharacteristic* zwiftControl = nullptr;
  volatile bool found = false;
  volatile bool connected = false;
  volatile bool ready = false;
  volatile uint32_t notifications = 0;
  volatile uint32_t drops = 0;
};

Peer trainer{"KICKR"};
Peer ride{"RIDE"};

// Towards the training app.
NimBLECharacteristic* appBikeData = nullptr;
NimBLECharacteristic* appPower = nullptr;
NimBLECharacteristic* appControl = nullptr;
NimBLECharacteristic* appStatus = nullptr;
volatile bool appConnected = false;
volatile int appLinks = 0;  // an app may connect for the buttons separately
volatile uint16_t controllingLink = BLE_HS_CONN_HANDLE_NONE;
NimBLECharacteristic* appBattery = nullptr;
volatile uint32_t appDrops = 0;
volatile uint32_t appGradeCommands = 0;

struct ControlReply {
  uint8_t op;
  uint8_t result;
  uint8_t status[7];
  uint8_t statusLen;
};
QueueHandle_t controlReplies = nullptr;

// Set in Bluetooth callbacks; loop() passes grade and gear to the trainer.
volatile int appGrade = 0;  // 0.01 %, as the app sent it
volatile float appHeadwind = 0;
volatile float appCrr = 0.004f;
volatile float appCw = 0.51f;
volatile int wantedGear = 0;  // 0-based
volatile bool limitHit = false;  // a shift found no gear left; until felt
portMUX_TYPE gearLock = portMUX_INITIALIZER_UNLOCKED;  // for changes that depend on the old gear
volatile bool autoPressed = false;   // these until loop() has seen them
volatile bool riderShifted = false;
volatile bool trainingPressed = false;
volatile int autoAdjust = 0;         // rpm to add to the target
constexpr int kAdjustRpm = 2;
volatile int autoTarget = 0;         // rpm, 0 = automatic shifting is off

volatile int lastPowerW = 0;
volatile uint32_t lastPowerMs = 0;
volatile float lastCadenceRpm = 0;
volatile uint32_t lastCadenceMs = 0;
volatile uint32_t lastPressed = 0;   // bits as in settings::Settings::keys
volatile uint32_t recentlyPressed = 0;  // since the keys page last asked
volatile uint32_t lastPressMs = 0;
struct KeyEvent {
  uint32_t pressed;
  uint32_t ms;
  bool lost;  // the Ride is gone: release everything
};
QueueHandle_t keyEvents = nullptr;  // from Bluetooth callbacks to keyTask
volatile int rideBattery = -1;  // percent, left controller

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

// Percent. Apps can send less than the real grade to make hills easier, but still
// calculate speed and climb with the real one.
float realGrade() {
  const int sent = appGrade, percent = settings::get().appPercent;
  // MyWhoosh 5.7.0 at 50 % sends 0.20 % on flat roads and exactly half on climbs.
  if (percent < 100 && abs(sent) <= 20) return 0;
  return static_cast<float>(sent) / percent;
}

// Zero once the KICKR has stopped reporting.
int currentPower() { return trainer.ready && millis() - lastPowerMs < 3000 ? lastPowerW : 0; }
int currentCadence() { return trainer.ready && millis() - lastCadenceMs < 3000 ? lroundf(lastCadenceRpm) : 0; }

void setRideBattery(int percent, const char* source) {
  if (percent == rideBattery) return;
  remote::logf("[%lu] BATTERY %d%% (was %d%%, from %s)\n", millis(), percent, int(rideBattery), source);
  rideBattery = percent;
  const uint8_t level = percent;
  appBattery->setValue(&level, 1);
  appBattery->notify();
}

// ---------------------------------------------------------------- app side

class AppServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
    appLinks = appLinks + 1;
    appConnected = true;
    remote::logf("[%lu] APP connected interval=%.1fms\n", millis(), info.getConnInterval() * 1.25);
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo& info, int reason) override {
    obc::bleLinkClosed(info.getConnHandle());
    bc2::linkClosed(info.getConnHandle());
    appLinks = max(0, appLinks - 1);
    appConnected = appLinks > 0;
    appDrops = appDrops + 1;
    const bool flat = !appConnected || info.getConnHandle() == controllingLink;
    if (flat) appGrade = 0;  // back to a flat road
    remote::logf("[%lu] APP disconnected reason=%d%s\n", millis(), reason, flat ? ", road set to flat" : "");
  }
} appServerCallbacks;

class AppControlCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo& info) override {
    controllingLink = info.getConnHandle();
    const NimBLEAttValue value = chr->getValue();
    if (value.size() == 0) return;
    const uint8_t* d = value.data();
    ControlReply reply = {d[0], 0x01, {}, 0};  // 0x01 = success
    switch (d[0]) {
      case 0x00:  // request control
        break;
      case 0x01:  // reset
        appGrade = 0;
        reply.status[0] = 0x01;
        reply.statusLen = 1;
        break;
      case 0x07:  // start or resume
        reply.status[0] = 0x04;
        reply.statusLen = 1;
        break;
      case 0x08:  // stop or pause
        appGrade = 0;
        reply.status[0] = 0x02;
        reply.status[1] = value.size() > 1 ? d[1] : 0x01;
        reply.statusLen = 2;
        break;
      case 0x11: {  // simulation: wind s16, grade s16 (0.01 %), crr u8, cw u8
        if (value.size() < 7) {
          reply.result = 0x03;  // invalid parameter
          break;
        }
        appHeadwind = static_cast<int16_t>(u16(d + 1)) * 0.001f;
        appGrade = static_cast<int16_t>(u16(d + 3));
        appCrr = d[5] * 0.0001f;
        appCw = d[6] * 0.01f;
        appGradeCommands = appGradeCommands + 1;
        reply.status[0] = 0x12;
        memcpy(reply.status + 1, d + 1, 6);
        reply.statusLen = 7;
        break;
      }
      default:
        reply.result = 0x02;  // not supported
        break;
    }
    if (d[0] != 0x11 || appGradeCommands <= 5) {
      remote::logf("[%lu] APP command %s-> result %d\n", millis(), hex(d, value.size()).c_str(), reply.result);
    }
    xQueueSend(controlReplies, &reply, 0);
  }
} appControlCallbacks;

class AppSubscribeCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic* chr, NimBLEConnInfo&, uint16_t value) override {
    remote::logf("[%lu] APP subscription %s = %d\n", millis(), chr->getUUID().toString().c_str(), value);
  }
} appSubscribeCallbacks;

void startAppServer() {
  NimBLEServer* server = NimBLEDevice::createServer();
  server->setCallbacks(&appServerCallbacks, false);
  server->advertiseOnDisconnect(false);  // loop() decides when to advertise

  NimBLEService* ftms = server->createService(kFtms);
  // Same measurements as the KICKR reports (speed, cadence, power). The only
  // target offered is indoor bike simulation (bit 13).
  const uint8_t feature[] = {0x03, 0x40, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00};
  ftms->createCharacteristic(kFtmsFeature, NIMBLE_PROPERTY::READ)->setValue(feature, sizeof(feature));
  appBikeData = ftms->createCharacteristic(kIndoorBikeData, NIMBLE_PROPERTY::NOTIFY);
  appBikeData->setCallbacks(&appSubscribeCallbacks);
  appStatus = ftms->createCharacteristic(kFtmsStatus, NIMBLE_PROPERTY::NOTIFY);
  appControl = ftms->createCharacteristic(kFtmsControl, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::INDICATE);
  appControl->setCallbacks(&appControlCallbacks);

  NimBLEService* power = server->createService(kCyclingPower);
  appPower = power->createCharacteristic(kPowerMeasurement, NIMBLE_PROPERTY::NOTIFY);
  appPower->setCallbacks(&appSubscribeCallbacks);
  const uint8_t powerFeature[] = {0x0C, 0x00, 0x00, 0x00};  // wheel and crank revolutions
  power->createCharacteristic(kPowerFeature, NIMBLE_PROPERTY::READ)->setValue(powerFeature, sizeof(powerFeature));
  const uint8_t location[] = {0x00};
  power->createCharacteristic(kSensorLocation, NIMBLE_PROPERTY::READ)->setValue(location, sizeof(location));

  NimBLEService* info = server->createService(kDeviceInfo);
  info->createCharacteristic(NimBLEUUID(static_cast<uint16_t>(0x2A29)), NIMBLE_PROPERTY::READ)
      ->setValue(std::string("DIY"));
  info->createCharacteristic(NimBLEUUID(static_cast<uint16_t>(0x2A24)), NIMBLE_PROPERTY::READ)
      ->setValue(std::string("Shiftling"));
  // The rest is what OpenBikeControl asks for.
  char serial[13];
  snprintf(serial, sizeof(serial), "%012llx", ESP.getEfuseMac());
  const std::pair<uint16_t, std::string> details[] = {{0x2A25, serial}, {0x2A26, "1.0"}, {0x2A27, "ESP32-S3"}};
  for (const auto& detail : details) {
    info->createCharacteristic(NimBLEUUID(detail.first), NIMBLE_PROPERTY::READ)->setValue(detail.second);
  }
  appBattery = server->createService(kBattery)->createCharacteristic(
      kBatteryLevel, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  const uint8_t unknownLevel = 100;
  appBattery->setValue(&unknownLevel, 1);
  obc::addBleService(server);
  const bool asBc2 = settings::get().bc2;
  if (asBc2) bc2::addService(server);

  server->start();

  NimBLEAdvertisementData data;
  data.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  data.addServiceUUID(kFtms);
  data.addServiceUUID(kCyclingPower);
  const uint8_t machine[] = {0x01, 0x20, 0x00};  // active, indoor bike
  data.setServiceData(kFtms, machine, sizeof(machine));
  data.setName(remote::deviceName());
  NimBLEDevice::getAdvertising()->setAdvertisementData(data);
  // No room left in the advertisement itself for a long identifier, and only one
  // fits here. As a BC2 we still offer OpenBikeControl over Bluetooth, but apps that
  // search for the identifier of its controller service will not find it.
  NimBLEAdvertisementData more;
  more.addServiceUUID(NimBLEUUID(asBc2 ? bc2::kServiceUuid : obc::kBleServiceUuid));
  // The short one of all OpenBikeControl devices, from version 2 of the protocol on.
  more.addServiceUUID(NimBLEUUID(static_cast<uint16_t>(0xFC13)));
  const bool ok = NimBLEDevice::getAdvertising()->setScanResponseData(more);
  remote::logf("[%lu] APP Bluetooth buttons as %s%s\n", millis(), asBc2 ? "CYCPLUS BC2" : "OpenBikeControl", ok ? "" : ": FAILED");
}

// Answers after the write itself has been acknowledged.
void sendControlReplies() {
  ControlReply reply;
  while (xQueueReceive(controlReplies, &reply, 0) == pdTRUE) {
    if (!appConnected) continue;
    const uint8_t response[] = {0x80, reply.op, reply.result};
    appControl->setValue(response, sizeof(response));
    appControl->indicate();
    if (reply.statusLen) {
      appStatus->setValue(reply.status, reply.statusLen);
      appStatus->notify();
    }
  }
}

// --------------------------------------------------------------- bike side

class ClientCallbacks : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient* client, int reason) override {
    Peer& peer = client == trainer.client ? trainer : ride;
    if (peer.connected) peer.drops = peer.drops + 1;
    peer.connected = false;
    peer.ready = false;
    peer.found = false;
    if (&peer == &ride) {
      lastPressed = 0;
      const KeyEvent event = {0, millis(), true};
      xQueueSend(keyEvents, &event, 0);
    }
    remote::logf("[%lu] %s disconnected reason=%d\n", millis(), peer.tag, reason);
  }
} clientCallbacks;

class ScanCallbacks : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* dev) override {
    const std::string mfg = dev->getManufacturerData();
    const bool isRideLeft =
        mfg.size() >= 3 &&
        u16(reinterpret_cast<const uint8_t*>(mfg.data())) == zwift_ride::kManufacturerId &&
        static_cast<uint8_t>(mfg[2]) == zwift_ride::kDeviceIdLeft;
    const bool isKickr = dev->getName().find("KICKR") != std::string::npos;
    Peer* peer = isKickr ? &trainer : isRideLeft ? &ride : nullptr;
    if (peer && !peer->connected && !peer->found) {
      peer->address = dev->getAddress();
      peer->found = true;
    }
  }
} scanCallbacks;

void adjustAuto(int rpm) {
  portENTER_CRITICAL(&gearLock);
  autoAdjust = autoAdjust + rpm;
  portEXIT_CRITICAL(&gearLock);
}

// A paddle counts as pulled in either direction and lets go at a lower value, so
// that it cannot flicker.
void onRideMessage(const uint8_t* d, size_t len) {
  zwift_ride::Keypad keypad;
  if (!zwift_ride::parseKeypad(d, len, keypad)) return;
  static bool pulled[2] = {};
  for (int i = 0; i < 2; ++i) pulled[i] = abs(keypad.analog[i]) >= (pulled[i] ? 25 : 45);
  const uint32_t pressed = (keypad.pressed & 0xFFFF) | (pulled[0] ? 1u << settings::kPaddleLeft : 0) |
                           (pulled[1] ? 1u << settings::kPaddleRight : 0);
  const uint32_t before = lastPressed;
  if (pressed == before) return;
  const uint32_t newlyPressed = pressed & ~before;
  lastPressed = pressed;
  recentlyPressed = recentlyPressed | newlyPressed;
  if (newlyPressed) lastPressMs = millis();

  const KeyEvent event = {pressed, millis(), false};
  xQueueSend(keyEvents, &event, 0);
}

void actOnKeys(const KeyPresses::Result& keys, const settings::Settings& s) {
  uint8_t held[2 * settings::kKeyCount];
  int count = 0;
  bool harder = false, easier = false;  // two keys at once still shift once
  int adjust = 0;
  for (int i = 0; i < 2 * settings::kKeyCount; ++i) {
    const bool isLong = i >= settings::kKeyCount;
    const int key = i % settings::kKeyCount;
    const uint8_t action = isLong ? s.longKeys[key] : s.keys[key];
    const bool isNew = (isLong ? keys.longNew : keys.shortNew) >> key & 1;
    const bool isHeld = (isLong ? keys.longHeld : keys.shortHeld) >> key & 1;
    if (action == settings::kHarder) harder = harder || isNew;
    else if (action == settings::kEasier) easier = easier || isNew;
    else if (action == settings::kAutoShift) autoPressed = autoPressed || isNew;
    else if (action == settings::kTraining) trainingPressed = trainingPressed || isNew;
    else if (action == settings::kCadenceUp) adjust += isNew ? kAdjustRpm : 0;
    else if (action == settings::kCadenceDown) adjust -= isNew ? kAdjustRpm : 0;
    else if (action != settings::kNothing && isHeld) held[count++] = action;
  }
  obc::update(held, count);
  if (adjust) adjustAuto(adjust);
  if (!harder && !easier) return;
  portENTER_CRITICAL(&gearLock);
  const int gear = wantedGear;
  if (harder) wantedGear = min(gear + 1, s.gearCount - 1);
  if (easier) wantedGear = max(int(wantedGear) - 1, 0);
  riderShifted = true;
  const bool atLimit = harder != easier && wantedGear == gear;
  portEXIT_CRITICAL(&gearLock);
  if (atLimit) limitHit = true;
}

// A task of its own, as loop() can be busy connecting for seconds.
void keyTask(void*) {
  KeyPresses presses;
  uint32_t pressed = 0;
  for (;;) {
    KeyEvent event;
    uint32_t now;
    if (xQueueReceive(keyEvents, &event, pdMS_TO_TICKS(20)) == pdTRUE) {
      pressed = event.pressed;
      now = event.ms;
      if (event.lost) presses.clear();
    } else {
      now = millis();
    }
    const settings::Settings s = settings::get();
    uint32_t hasLong = 0;
    for (int i = 0; i < settings::kKeyCount; ++i) hasLong |= s.longKeys[i] != settings::kNothing ? 1u << i : 0;
    actOnKeys(presses.update(pressed, hasLong, now), s);
  }
}

void onNotify(NimBLERemoteCharacteristic* chr, uint8_t* data, size_t len, bool) {
  Peer& peer = chr->getClient() == trainer.client ? trainer : ride;
  peer.notifications = peer.notifications + 1;
  const NimBLEUUID& uuid = chr->getUUID();
  if (&peer == &ride) {
    if (uuid == kBatteryLevel && len >= 1) setRideBattery(data[0], "battery service");
    if (uuid == kZwiftNotify && len >= 3 && data[0] == 0x19) {
      // Periodic message that seems to carry the battery level: log changes.
      static std::string lastRaw;
      const std::string raw = hex(data, len);
      if (raw != lastRaw) remote::logf("[%lu] BATTERY? message %s\n", millis(), raw.c_str());
      lastRaw = raw;
    }
    if (uuid == kZwiftNotify) onRideMessage(data, len);
  } else if (uuid == kPowerMeasurement) {
    if (len >= 4) lastPowerW = static_cast<int16_t>(u16(data + 2)), lastPowerMs = millis();
    if (appConnected) appPower->notify(data, len);
  } else if (uuid == kIndoorBikeData) {
    // Flag bit 0 clear = speed present; bit 1 = average speed; bit 2 = cadence.
    const uint16_t flags = len >= 2 ? u16(data) : 0;
    const size_t pos = 2 + (flags & 1 ? 0 : 2) + (flags & 2 ? 2 : 0);
    if ((flags & 4) && pos + 2 <= len) lastCadenceRpm = u16(data + pos) * 0.5f, lastCadenceMs = millis();
    if (appConnected) appBikeData->notify(data, len);
  }
}

bool subscribe(Peer& peer, const NimBLEUUID& service, const NimBLEUUID& characteristic) {
  auto* svc = peer.client->getService(service);
  auto* chr = svc ? svc->getCharacteristic(characteristic) : nullptr;
  const bool ok = chr && chr->subscribe(chr->canNotify(), onNotify);
  if (!ok) {
    remote::logf("[%lu] %s cannot subscribe to %s\n", millis(), peer.tag, characteristic.toString().c_str());
  }
  return ok;
}

bool sendZwift(Peer& peer, const uint8_t* data, size_t len) {
  auto* chr = peer.connected ? peer.zwiftControl : nullptr;
  const bool ok = chr && chr->writeValue(data, len, chr->canWrite());
  if (!ok) remote::logf("[%lu] %s send FAILED: %s\n", millis(), peer.tag, hex(data, len).c_str());
  return ok;
}

bool setUpPeer(Peer& peer) {
  peer.zwiftControl = nullptr;
  const NimBLEUUID& service = peer.client->getService(kZwiftNew) ? kZwiftNew : kZwiftOld;
  auto* zwift = peer.client->getService(service);
  if (!zwift) {
    remote::logf("[%lu] %s has no Zwift service\n", millis(), peer.tag);
    return false;
  }
  peer.zwiftControl = zwift->getCharacteristic(kZwiftControl);
  bool ok = peer.zwiftControl != nullptr;
  ok = ok && subscribe(peer, service, kZwiftNotify) && subscribe(peer, service, kZwiftReply);
  if (ok && &peer == &trainer) {
    ok = subscribe(peer, kCyclingPower, kPowerMeasurement) && subscribe(peer, kFtms, kIndoorBikeData);
  }
  if (!ok || !sendZwift(peer, reinterpret_cast<const uint8_t*>("RideOn"), 6)) return false;
  if (&peer == &ride && subscribe(peer, kBattery, kBatteryLevel)) {
    const NimBLEAttValue level = peer.client->getService(kBattery)->getCharacteristic(kBatteryLevel)->readValue();
    if (level.size() >= 1) setRideBattery(level.data()[0], "battery service");
  }
  delay(300);  // let the greeting settle before the first command
  return peer.connected;
}

void connectPeer(Peer& peer) {
  if (!peer.client) {
    peer.client = NimBLEDevice::createClient();
    peer.client->setClientCallbacks(&clientCallbacks, false);
    peer.client->setConnectTimeout(5000);
  }
  remote::logf("[%lu] %s connecting\n", millis(), peer.tag);
  if (!peer.client->connect(peer.address)) {
    remote::logf("[%lu] %s connect FAILED err=%d\n", millis(), peer.tag, peer.client->getLastError());
    peer.found = false;
    return;
  }
  peer.connected = true;
  if (setUpPeer(peer)) {
    peer.ready = true;
    remote::logf("[%lu] %s ready\n", millis(), peer.tag);
  } else {
    remote::logf("[%lu] %s setup failed, reconnecting\n", millis(), peer.tag);
    peer.client->disconnect();
    delay(500);
  }
}

enum Side : uint8_t { kLeft = 0, kRight = 1, kBoth = 2 };

// One buzz. Sent without waiting for an answer, so that it never delays the next
// shift. The pattern 0x20 stored in the controller, meant for "no gear left", is not
// used: the Ride often ignored it.
void vibrate(Side side, bool isLong = false) {
  auto* chr = ride.ready ? ride.zwiftControl : nullptr;
  if (!chr || !settings::get().vibrate) return;
  // The wave has 1 to 15 values: 0 = strongest, 127 = off.
  const uint8_t values = isLong ? 15 : 4;
  uint8_t command[11 + 15] = {0x12, 0x12, static_cast<uint8_t>(values + 8), 0x0A, static_cast<uint8_t>(values + 6),
                              0x08, side, 0x10, 0x00, 0x22, values};
  if (!isLong) command[12] = command[13] = 30;
  const bool ok = chr->writeValue(command, 11 + values, false);
  static const char* const kNames[] = {"left", "right", "both"};
  remote::logf("[%lu] VIBRATE %s%s%s\n", millis(), kNames[side], isLong ? " long" : "", ok ? "" : " FAILED");
}

// Several buzzes on both sides. A new series replaces one that is still going on.
struct {
  int left = 0;
  bool isLong = false;
  uint32_t nextMs = 0;
} series;

void vibrateSeries(int count, bool isLong) {
  series.left = count;
  series.isLong = isLong;
  series.nextMs = millis();
}

void continueSeries() {
  if (limitHit) {
    limitHit = false;
    vibrateSeries(2, false);  // no gear left, or nothing to do
  }
  if (!series.left || static_cast<int32_t>(millis() - series.nextMs) < 0) return;
  --series.left;
  vibrate(kBoth, series.isLong);
  series.nextMs = millis() + (series.isLong ? 700 : 180);
}

// Three short buzzes once a training has begun, three long ones once it is saved.
void updateTraining() {
  if (trainingPressed) {
    trainingPressed = false;
    ride_log::setTraining(!ride_log::totals().training);
  }
  static bool was = false;
  const bool is = ride_log::totals().training;
  if (is == was) return;
  was = is;
  vibrateSeries(3, !is);
  remote::logf("[%lu] TRAINING %s\n", millis(), is ? "started" : "ended");
}

void updateAutoShift() {
  static AutoShift automatic;
  static uint32_t lastMs = 0;
  const uint32_t now = millis();
  if (autoPressed) {
    autoPressed = false;
    if (automatic.on()) {
      automatic.switchOff();
      vibrate(kBoth);
    } else if (automatic.switchOn(now)) {
      vibrate(kBoth);
    } else {
      limitHit = true;  // not pedalling, so there is no cadence to keep
    }
    autoTarget = lroundf(automatic.target());
    remote::logf("[%lu] AUTO %s target=%d\n", millis(), automatic.on() ? "on" : "off", int(autoTarget));
  }
  portENTER_CRITICAL(&gearLock);
  const int adjust = autoAdjust;
  autoAdjust = 0;
  portEXIT_CRITICAL(&gearLock);
  if (adjust && automatic.on()) {
    automatic.adjust(adjust);
    autoTarget = lroundf(automatic.target());
    vibrate(adjust > 0 ? kRight : kLeft);
    remote::logf("[%lu] AUTO target=%d\n", millis(), int(autoTarget));
  } else if (adjust) {
    limitHit = true;  // nothing to adjust
  }
  if (now - lastMs < 100) return;
  lastMs = now;
  const settings::Settings s = settings::get();
  portENTER_CRITICAL(&gearLock);
  const int gear = wantedGear;
  const bool shifted = riderShifted;
  riderShifted = false;
  portEXIT_CRITICAL(&gearLock);
  if (shifted) automatic.riderShifted(now);
  if (gear >= s.gearCount) return;  // the list has just become shorter
  const int next = automatic.update(currentCadence(), currentPower(), gear, s.gears, s.gearCount, now);
  if (next == gear) return;
  portENTER_CRITICAL(&gearLock);
  const bool taken = !riderShifted && wantedGear == gear;  // the rider goes first
  if (taken) wantedGear = next;
  portEXIT_CRITICAL(&gearLock);
  if (taken) {
    remote::logf("[%lu] AUTO gear %d -> %d cadence=%.1f target=%d\n", millis(), gear + 1, next + 1,
                 automatic.cadence(), int(autoTarget));
  }
}

// Sends grade and gear when they change, and both after every (re)connection.
void updateTrainer() {
  static int sentGrade = INT32_MAX;
  static uint32_t sentRatio = 0;
  static uint32_t lastGradeMs = 0;
  static int sentGear = -1;
  if (!trainer.ready) {
    sentGrade = INT32_MAX;
    sentGear = -1;
    limitHit = false;
    sentRatio = 0;
    return;
  }
  uint8_t command[zwift_trainer::kMaxCommand];
  const int gear = wantedGear;
  const settings::Settings s = settings::get();
  const uint32_t ratio = s.gears[gear];
  const int grade = constrain(appGrade * s.hillPercent / 100, kMinGrade, kMaxGrade);
  // First the road, then the gear, as in the verified shifting test.
  if (grade != sentGrade && (sentGrade == INT32_MAX || millis() - lastGradeMs >= kMinSendIntervalMs)) {
    lastGradeMs = millis();
    if (sendZwift(trainer, command, zwift_trainer::encodeSimulation(command, grade))) sentGrade = grade;
  }
  if (ratio != sentRatio && sentGrade != INT32_MAX) {
    if (sendZwift(trainer, command, zwift_trainer::encodeGear(command, ratio))) {
      // Only once the trainer has the gear, and not for the first one.
      if (sentGear >= 0 && gear != sentGear) vibrate(gear > sentGear ? kRight : kLeft);
      sentGear = gear;
      sentRatio = ratio;
      remote::logf("[%lu] GEAR %d ratio=%.2f grade=%.2f%%\n", millis(), gear + 1, ratio / 10000.0,
                   grade / 100.0);
    }
  }
}

// ------------------------------------------------------------------ status

std::string statusText() {
  const settings::Settings s = settings::get();
  char buf[420];
  const int power = lastPowerW;
  const float cadence = lastCadenceRpm;
  snprintf(buf, sizeof(buf),
           "KICKR: %s (drops: %lu)\nZwift Ride: %s (drops: %lu)\nTraining app: %s (drops: %lu)\nButtons in app: %s\nLeft controller battery: %d %%\n\n"
           "Gear: %d of %d (ratio %.2f)\nRoad: %.1f %%\nPower: %d W\nCadence: %.0f rpm\n\nRunning for %lu s",
           trainer.ready ? "ready" : "searching...", static_cast<unsigned long>(trainer.drops),
           ride.ready ? "ready" : "searching...", static_cast<unsigned long>(ride.drops),
           appConnected ? "connected" : ("waiting, pair " + remote::deviceName()).c_str(), static_cast<unsigned long>(appDrops),
           obc::bluetoothApps() ? "connected (Bluetooth)" : obc::connectedApps() ? "connected (Wi-Fi)" : "not connected",
           int(rideBattery), int(wantedGear) + 1, s.gearCount, s.gears[wantedGear] / 10000.0, realGrade(), power, cadence,
           millis() / 1000);
  return buf;
}

// --------------------------------------------------------------- web pages

extern const char kHudPage[] asm("_binary_web_hud_html_start");
extern const char kKeysPage[] asm("_binary_web_keys_html_start");
extern const char kRidesPage[] asm("_binary_web_rides_html_start");
extern const char kSettingsPage[] asm("_binary_web_settings_html_start");

void handleLive(WebServer& server) {
  const settings::Settings s = settings::get();
  const ride_log::Totals t = ride_log::totals();
  const int gear = wantedGear;
  const ride_log::Ended e = ride_log::lastTraining();
  char json[800];
  snprintf(json, sizeof(json),
           "{\"ride\":%lu,\"samples\":%lu,\"seconds\":%lu,\"gear\":%d,\"gears\":%d,\"ratio\":%.2f,"
           "\"power\":%d,\"cadence\":%d,\"grade\":%.2f,\"speed\":%.1f,\"distance\":%.0f,\"climb\":%.0f,"
           "\"kj\":%.0f,\"average\":%.0f,\"ftp\":%d,\"kickr\":%s,\"controls\":%s,\"app\":%s,"
           "\"buttons\":%s,\"battery\":%d,\"auto\":%d,\"training\":%s,"
           "\"ended\":{\"count\":%lu,\"seconds\":%lu,\"distance\":%.0f,\"ok\":%s}}",
           static_cast<unsigned long>(t.rideId), static_cast<unsigned long>(t.samples),
           static_cast<unsigned long>(t.seconds), gear + 1, s.gearCount, s.gears[gear] / 10000.0,
           currentPower(), currentCadence(), realGrade(), t.speed * 3.6, t.distanceM, t.climbM,
           t.energyJ / 1000, t.seconds ? t.energyJ / t.seconds : 0.0f, s.ftpWatts,
           trainer.ready ? "true" : "false", ride.ready ? "true" : "false", appConnected ? "true" : "false",
           obc::connectedApps() ? "true" : "false", int(rideBattery), int(autoTarget),
           t.training ? "true" : "false", static_cast<unsigned long>(e.count),
           static_cast<unsigned long>(e.seconds), e.distanceM, e.ok ? "true" : "false");
  server.send(200, "application/json", json);
}

// Samples from ?from=N on, in several parts if there are many.
void handleHistory(WebServer& server) {
  constexpr size_t kMaxSamples = 1200;
  static ride_log::Sample* part =
      static_cast<ride_log::Sample*>(ps_malloc(kMaxSamples * sizeof(ride_log::Sample)));
  if (!part) return server.send(500, "text/plain", "no memory");
  const size_t count = ride_log::copySamples(strtoul(server.arg("from").c_str(), nullptr, 10), part, kMaxSamples);
  const size_t bytes = count * sizeof(ride_log::Sample);
  server.setContentLength(bytes);
  server.send(200, "application/octet-stream", "");
  if (bytes) server.sendContent(reinterpret_cast<const char*>(part), bytes);
}

void handleGetSettings(WebServer& server) {
  const settings::Settings s = settings::get();
  std::string json = "{\"gears\":[";
  for (int i = 0; i < s.gearCount; ++i) json += (i ? "," : "") + std::to_string(s.gears[i]);
  json += "],\"start\":" + std::to_string(s.startGear) + ",\"hill\":" + std::to_string(s.hillPercent) +
          ",\"share\":" + std::to_string(s.appPercent) +
          ",\"ftp\":" + std::to_string(s.ftpWatts) + ",\"kg\":" + std::to_string(s.riderKg) +
          ",\"vibrate\":" + (s.vibrate ? "1" : "0") +
          ",\"bc2\":" + (s.bc2 ? "1" : "0") + "}";
  server.send(200, "application/json", json.c_str());
}

void handleSetSettings(WebServer& server) {
  if (!remote::requireOwnPage(server)) return;
  settings::Settings s = settings::get();
  // Gear ratios x10000, separated by commas.
  s.gearCount = 0;
  const String gears = server.arg("gears");
  const char* p = gears.c_str();
  while (*p) {
    char* end;
    const uint32_t ratio = strtoul(p, &end, 10);
    if (end == p || s.gearCount == settings::kMaxGears) {
      s.gearCount = 0;  // refused below
      break;
    }
    s.gears[s.gearCount++] = ratio;
    p = *end == ',' ? end + 1 : end;
  }
  s.startGear = server.arg("start").toInt();
  s.hillPercent = server.arg("hill").toInt();
  if (server.hasArg("share")) s.appPercent = server.arg("share").toInt();
  s.ftpWatts = server.arg("ftp").toInt();
  s.riderKg = server.arg("kg").toInt();
  if (server.hasArg("bc2")) s.bc2 = server.arg("bc2") != "0";
  if (server.hasArg("vibrate")) s.vibrate = server.arg("vibrate") != "0";
  const std::string problem = settings::set(s);
  if (!problem.empty()) return server.send(400, "text/plain; charset=utf-8", problem.c_str());
  wantedGear = min(int(wantedGear), s.gearCount - 1);  // the list may be shorter now
  remote::logf("[%lu] SETTINGS saved: %d gears, start %d, hills %d%%\n", millis(), s.gearCount,
               s.startGear, s.hillPercent);
  server.send(200, "text/plain", "ok");
}

std::string numberList(const uint8_t* values, int count) {
  std::string out = "[";
  for (int i = 0; i < count; ++i) out += (i ? "," : "") + std::to_string(values[i]);
  return out + "]";
}

// Also tells which keys are held, for the picture on the keys page.
void handleGetKeys(WebServer& server) {
  const settings::Settings s = settings::get(), standard;
  const obc::App app = obc::app();
  const uint32_t pressed = lastPressed | recentlyPressed;
  recentlyPressed = 0;
  const std::string json = "{\"keys\":" + numberList(s.keys, settings::kKeyCount) +
                           ",\"long\":" + numberList(s.longKeys, settings::kKeyCount) +
                           ",\"standard\":" + numberList(standard.keys, settings::kKeyCount) +
                           ",\"pressed\":" + std::to_string(pressed) +
                           ",\"ride\":" + (ride.ready ? "true" : "false") +
                           ",\"app\":" + remote::jsonString(app.name) +
                           ",\"known\":" + numberList(app.actions, app.actionCount) + "}";
  server.send(200, "application/json", json.c_str());
}

// Exactly one number per key, separated by commas.
bool readKeys(const String& list, uint8_t* keys) {
  const char* p = list.c_str();
  for (int i = 0; i < settings::kKeyCount; ++i) {
    char* end;
    const unsigned long value = strtoul(p, &end, 10);
    if (end == p || value > 255 || *end != (i + 1 < settings::kKeyCount ? ',' : '\0')) return false;
    keys[i] = value;
    p = end + 1;
  }
  return true;
}

void handleSetKeys(WebServer& server) {
  if (!remote::requireOwnPage(server)) return;
  settings::Settings s = settings::get();
  const bool ok = readKeys(server.arg("keys"), s.keys) &&
                  (!server.hasArg("long") || readKeys(server.arg("long"), s.longKeys));
  const std::string problem = ok ? settings::set(s) : "Die Tastenliste ist unvollständig.";
  if (!problem.empty()) return server.send(400, "text/plain; charset=utf-8", problem.c_str());
  remote::logf("[%lu] KEYS saved: %s| long: %s\n", millis(), hex(s.keys, sizeof(s.keys)).c_str(),
               hex(s.longKeys, sizeof(s.longKeys)).c_str());
  server.send(200, "text/plain", "ok");
}

void addRoutes(WebServer& server) {
  server.on("/keys", HTTP_GET, [&server] { server.send_P(200, "text/html", kKeysPage); });
  server.on("/api/keys", HTTP_GET, [&server] { handleGetKeys(server); });
  server.on("/api/keys", HTTP_POST, [&server] { handleSetKeys(server); });
  server.on("/", HTTP_GET, [&server] { server.send_P(200, "text/html", kHudPage); });
  server.on("/settings", HTTP_GET, [&server] { server.send_P(200, "text/html", kSettingsPage); });
  server.on("/rides", HTTP_GET, [&server] { server.send_P(200, "text/html", kRidesPage); });
  ride_store::addRoutes(server);
  server.on("/api/live", HTTP_GET, [&server] { handleLive(server); });
  server.on("/api/history", HTTP_GET, [&server] { handleHistory(server); });
  server.on("/api/settings", HTTP_GET, [&server] { handleGetSettings(server); });
  server.on("/api/settings", HTTP_POST, [&server] { handleSetSettings(server); });
  server.on("/api/training", HTTP_POST, [&server] {
    if (!remote::requireOwnPage(server)) return;
    ride_log::setTraining(server.arg("on") == "1");
    server.send(200, "text/plain", "ok");
  });
  server.on("/api/auto", HTTP_POST, [&server] {
    if (!remote::requireOwnPage(server)) return;
    adjustAuto(server.arg("up") == "1" ? kAdjustRpm : -kAdjustRpm);
    server.send(200, "text/plain", "ok");
  });
}

void rideTask(void*) {
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(1000));
    ride_log::Input in;
    in.powerW = currentPower();
    in.cadence = currentCadence();
    in.gear = wantedGear + 1;
    in.massKg = settings::get().riderKg + kBikeKg;
    in.road.gradePercent = realGrade();
    in.road.headwind = appHeadwind;
    in.road.crr = appCrr;
    in.road.cw = appCw;
#ifdef SIMULATE_RIDE
    for (int i = 0; i < 20; ++i) {
      static uint32_t t = 0;
      ++t;
      in.powerW = 180 + 60 * sinf(t / 40.0f);
      in.cadence = 85;
      in.road.gradePercent = 3 * sinf(t / 150.0f);
      ride_log::tick(in, 1.0f);
    }
    continue;
#endif
    ride_log::tick(in, 1.0f);
  }
}

// Red = nothing, blue = KICKR only, purple = Ride only, green = both ready,
// turquoise = app connected too, white flash = button, blinking = no Wi-Fi,
// yellow = our own Wi-Fi setup network is open, steady white = letting go of the
// BOOT button now resets everything.
void ledTask(void*) {
  for (;;) {
    uint8_t r = 0, g = 0, b = 0;
    if (trainer.ready && ride.ready) g = 30, b = appConnected ? 30 : 0;
    else if (trainer.ready) b = 40;
    else if (ride.ready) r = 25, b = 25;
    else r = 30;
    if (lastPressMs && millis() - lastPressMs < 200) r = g = b = 60;
    if ((millis() / 400) % 2) {
      if (remote::setupNetworkOpen()) r = 40, g = 25, b = 0;
      else if (!remote::wifiConnected()) r = g = b = 0;
    }
    if (remote::resetArmed()) r = g = b = 80;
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
  settings::begin();
  wantedGear = settings::get().startGear - 1;
  ride_log::begin();
  remote::setStatusProvider(statusText);
  remote::setRoutes(addRoutes);
  remote::begin();
  remote::logf("\nshiftling PROXY | %s | psram=%u heap=%u reset=%d\n", remote::deviceName().c_str(), ESP.getPsramSize(), ESP.getFreeHeap(),
               esp_reset_reason());
  ride_store::begin();
  xTaskCreate(rideTask, "ride", 8192, nullptr, 1, nullptr);
  xTaskCreate(ledTask, "led", 3072, nullptr, 1, nullptr);
  controlReplies = xQueueCreate(16, sizeof(ControlReply));
  obc::begin();
  keyEvents = xQueueCreate(32, sizeof(KeyEvent));
  xTaskCreate(keyTask, "keys", 6144, nullptr, 3, nullptr);

  NimBLEDevice::init(remote::deviceName());
  startAppServer();
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCallbacks, false);
  scan->setActiveScan(true);
}

void loop() {
  NimBLEScan* scan = NimBLEDevice::getScan();
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();

  for (Peer* peer : {&trainer, &ride}) {
    if (peer->found && !peer->connected) {
      scan->stop();
      delay(50);
      connectPeer(*peer);
      updateTrainer();
    }
  }
  // The search has no time limit but is restarted here, to drop old results. If it
  // ended by itself, the library could still be reading the results in its own
  // task while start() deletes them, which crashed the board.
  static uint32_t scanSinceMs = 0;
  if (scan->isScanning() && millis() - scanSinceMs > 10000) {
    scan->stop();
    delay(50);
  }
  if ((!trainer.connected || !ride.connected) && !scan->isScanning()) {
    // By default the search listens all the time. Wi-Fi shares the antenna, and a
    // phone joining our setup network needs answers in time: search 10 % then.
    const bool sharing = remote::setupNetworkOpen();
    scan->setInterval(sharing ? 300 : 0);  // ms, 0 = default
    scan->setWindow(sharing ? 30 : 0);
    scan->start(0, false, true);
    scanSinceMs = millis();
  }
  // Offer the trainer to the app only while there is a real one behind it.
  // An app that already uses the trainer still has to find us as a controller,
  // so stay visible, more quietly, until one listens to the buttons. One link
  // is kept free for that.
  const bool wantButtons = appLinks == 1 && !obc::bluetoothApps() && !bc2::listening();
  static uint32_t retryAtMs = 0;
  if (trainer.ready && (appLinks == 0 || wantButtons) && !advertising->isAdvertising() &&
      static_cast<int32_t>(millis() - retryAtMs) >= 0) {
    const uint16_t interval = appLinks ? 800 : 0;  // x 0.625 ms, 0 = default
    advertising->setMinInterval(interval);
    advertising->setMaxInterval(interval);
    const bool ok = advertising->start();
    // Starting fails while a connection is being made: just try again later.
    if (!ok) retryAtMs = millis() + 500;
    if (ok) remote::logf("[%lu] APP advertising as %s%s\n", millis(), remote::deviceName().c_str(), appLinks ? " for buttons" : "");
  } else if (!trainer.ready && advertising->isAdvertising()) {
    advertising->stop();
  }

  sendControlReplies();
  bc2::loop();
  updateTraining();
  updateAutoShift();
  updateTrainer();
  continueSeries();

  static uint32_t lastStatusMs = 0;
  if (millis() - lastStatusMs >= 2000) {
    lastStatusMs = millis();
    remote::logf("[%lu] STATUS kickr=%d ride=%d app=%d drops=%lu/%lu/%lu gear=%d grade=%.2f power=%d cadence=%.0f "
                 "notif=%lu/%lu gradecmds=%lu heap=%u\n",
                 millis(), trainer.ready, ride.ready, appConnected, static_cast<unsigned long>(trainer.drops),
                 static_cast<unsigned long>(ride.drops), static_cast<unsigned long>(appDrops), wantedGear + 1,
                 appGrade / 100.0, lastPowerW, lastCadenceRpm,
                 static_cast<unsigned long>(trainer.notifications),
                 static_cast<unsigned long>(ride.notifications), static_cast<unsigned long>(appGradeCommands),
                 ESP.getFreeHeap());
  }
  delay(5);
}
