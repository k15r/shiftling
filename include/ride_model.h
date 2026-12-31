// Estimates road speed from power, grade and the app's own air and rolling
// resistance values. Training apps do not tell the trainer how fast the rider
// is, and with virtual gears the flywheel speed says nothing about the road.
#pragma once

#include <math.h>

namespace ride_model {

struct Road {
  float gradePercent = 0;
  float headwind = 0;  // m/s
  float crr = 0.004f;
  float cw = 0.51f;  // kg/m, as in FTMS: drag = cw / 2 * v^2
};

// Speed in m/s after dt seconds.
inline float nextSpeed(float speed, float powerW, const Road& road, float massKg, float dt) {
  constexpr float kGravity = 9.81f;
  constexpr float kStep = 0.05f;
  const float angle = atanf(road.gradePercent / 100);
  const float slope = massKg * kGravity * sinf(angle);
  const float rolling = massKg * kGravity * cosf(angle) * road.crr;
  for (float t = 0; t < dt; t += kStep) {
    const float air = speed + road.headwind;
    // Below walking pace P/v would grow without limit.
    const float drive = powerW / fmaxf(speed, 1.5f);
    const float drag = 0.5f * road.cw * air * fabsf(air) + (speed > 0 ? rolling : 0);
    speed = fmaxf(0, speed + (drive - slope - drag) / massKg * kStep);
  }
  return fminf(speed, 30);
}

}  // namespace ride_model
