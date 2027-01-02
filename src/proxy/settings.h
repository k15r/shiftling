// Rider settings, changed on the settings page and kept in flash.
#pragma once

#include <stdint.h>

#include <string>

namespace settings {

constexpr int kMaxGears = 30;
// The range of Zwift's own virtual gears, ratio x10000.
constexpr uint32_t kMinRatio = 7500;
constexpr uint32_t kMaxRatio = 54900;

// Inputs in the order of the Ride's button bits, then the two paddles.
constexpr int kKeyCount = 18;
constexpr int kPaddleLeft = 16, kPaddleRight = 17;
// What a key does: one of these, or an action of OpenBikeControl (obc::kActions).
constexpr uint8_t kNothing = 0x00, kHarder = 0xF1, kEasier = 0xF2, kAutoShift = 0xF3,
                  kCadenceUp = 0xF4, kCadenceDown = 0xF5, kTraining = 0xF6;

struct Settings {
  uint32_t gears[kMaxGears] = {7500,  8700,  9900,  11100, 12300, 13800, 15300, 16800,
                               18600, 20400, 22200, 24000, 26100, 28200, 30300, 32400,
                               34900, 37400, 39900, 42400, 45400, 48400, 51400, 54900};
  int gearCount = 24;
  int startGear = 12;         // 1-based
  int hillPercent = 100;      // how much of the app's road grade reaches the trainer
  int appPercent = 100;       // how much of the real grade the app sends, as set there
  int ftpWatts = 200;         // reference line in the power graph
  int riderKg = 75;           // for the estimated speed
  bool vibrate = true;        // the controller, on every shift
  bool bc2 = false;           // also pose as a CYCPLUS BC2, see bc2.h; read at the start only
  // left up right down, A B Y Z, left: two shift, power-up, Z; right: the same; paddles
  uint8_t keys[kKeyCount] = {0x12,    0x10,    0x13,    0x11,     0x14,    0x15,    0x16,    0x40,     kEasier,
                             kEasier, kEasier, kNothing, kHarder, kHarder, kHarder, kNothing, 0x18, 0x19};
  uint8_t longKeys[kKeyCount] = {};  // the same for a long press, kNothing = no difference
};

void begin();
Settings get();  // safe from any task

// Checks and stores. Returns a message for the rider, empty on success.
std::string set(const Settings& wanted);

}  // namespace settings
