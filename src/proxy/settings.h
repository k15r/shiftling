// Rider settings, changed on the settings page and kept in flash.
#pragma once

#include <stdint.h>

#include <string>

namespace settings {

constexpr int kMaxGears = 30;
// The range of Zwift's own virtual gears, ratio x10000.
constexpr uint32_t kMinRatio = 7500;
constexpr uint32_t kMaxRatio = 54900;

struct Settings {
  uint32_t gears[kMaxGears] = {7500,  8700,  9900,  11100, 12300, 13800, 15300, 16800,
                               18600, 20400, 22200, 24000, 26100, 28200, 30300, 32400,
                               34900, 37400, 39900, 42400, 45400, 48400, 51400, 54900};
  int gearCount = 24;
  int startGear = 12;         // 1-based
  int hillPercent = 100;      // how much of the app's road grade reaches the trainer
  int ftpWatts = 200;         // reference line in the power graph
  int riderKg = 75;           // for the estimated speed
  bool arrowsNavigate = true;  // else the arrows steer, like the paddles
};

void begin();
Settings get();  // safe from any task

// Checks and stores. Returns a message for the rider, empty on success.
std::string set(const Settings& wanted);

}  // namespace settings
