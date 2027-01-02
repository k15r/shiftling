// Records the current ride once per second, for the graphs on the HUD,
// and saves it to flash along the way.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ride_model.h"

namespace ride_log {

// Sent to the browser as is (little endian), see web/hud.html.
struct __attribute__((packed)) Sample {
  uint32_t distanceDm;
  int16_t elevationDm;  // relative to the start
  int16_t powerW;
  int16_t gradeX100;
  uint8_t cadence;
  uint8_t gear;  // 1-based
};
static_assert(sizeof(Sample) == 12, "the browser relies on this layout");

struct Input {
  int powerW;
  int cadence;
  int gear;
  float massKg;
  ride_model::Road road;
};

struct Totals {
  uint32_t rideId;
  uint32_t samples;  // seconds ridden, as long as the recording has room
  uint32_t seconds;
  float speed;  // m/s
  float distanceM;
  float climbM;
  float energyJ;
  bool training;  // started by the rider, kept whatever its length
};

// The training that ended last, so that the display can confirm it.
struct Ended {
  uint32_t count;  // since the start of the board
  uint32_t seconds;
  float distanceM;
  bool ok;  // all of it is in flash
};

void begin();
void tick(const Input& input, float dt);  // call about once per second
Totals totals();
Ended lastTraining();
size_t copySamples(uint32_t from, Sample* out, size_t max);
// Starts or ends a training. Either way the ride so far is closed and a new one
// begins. Done by the next tick().
void setTraining(bool on);

}  // namespace ride_log
