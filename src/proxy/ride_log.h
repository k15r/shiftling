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
};

void begin();
void tick(const Input& input, float dt);  // call about once per second
Totals totals();
size_t copySamples(uint32_t from, Sample* out, size_t max);
void reset();  // ends the ride, which stays saved, and begins a new one

}  // namespace ride_log
