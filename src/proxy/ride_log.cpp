#include "ride_log.h"

#include <Arduino.h>

namespace ride_log {
namespace {

constexpr size_t kMaxSamples = 8 * 3600;
// Coasting without pedalling is normal, but a parked bike must not roll on.
constexpr float kMaxCoastSeconds = 90;
constexpr uint32_t kNewRideAfterMs = 2 * 3600 * 1000;

SemaphoreHandle_t lock = nullptr;
Sample* samples = nullptr;
Totals now = {};
float elevationM = 0;
float coastSeconds = 0;
uint32_t lastMovingMs = 0;

void clear() {
  const uint32_t id = now.rideId;
  now = {};
  now.rideId = id + 1;
  elevationM = 0;
  coastSeconds = 0;
}

}  // namespace

void begin() {
  lock = xSemaphoreCreateMutex();
  samples = static_cast<Sample*>(ps_malloc(kMaxSamples * sizeof(Sample)));
  now.rideId = esp_random() & 0x3FFFFFFF;  // differs after a reboot
}

void tick(const Input& in, float dt) {
  xSemaphoreTake(lock, portMAX_DELAY);
  const bool pedalling = in.powerW > 0 || in.cadence > 0;
  if (pedalling && now.seconds && millis() - lastMovingMs > kNewRideAfterMs) clear();
  coastSeconds = pedalling ? 0 : coastSeconds + dt;
  // Only pedalling starts a ride: a slope alone must not set the bike off.
  if (coastSeconds > kMaxCoastSeconds || (!pedalling && now.speed <= 0.3f)) {
    now.speed = 0;
  } else {
    now.speed = ride_model::nextSpeed(now.speed, max(in.powerW, 0), in.road, in.massKg, dt);
    const float distance = now.speed * dt;
    const float rise = distance * sinf(atanf(in.road.gradePercent / 100));
    now.distanceM += distance;
    elevationM += rise;
    if (rise > 0) now.climbM += rise;
    now.energyJ += max(in.powerW, 0) * dt;
    now.seconds++;
    lastMovingMs = millis();
    if (samples && now.samples < kMaxSamples) {
      samples[now.samples++] = {static_cast<uint32_t>(now.distanceM * 10),
                                static_cast<int16_t>(constrain(elevationM * 10, -32000.0f, 32000.0f)),
                                static_cast<int16_t>(in.powerW),
                                static_cast<int16_t>(in.road.gradePercent * 100),
                                static_cast<uint8_t>(constrain(in.cadence, 0, 255)),
                                static_cast<uint8_t>(in.gear)};
    }
  }
  xSemaphoreGive(lock);
}

Totals totals() {
  xSemaphoreTake(lock, portMAX_DELAY);
  const Totals copy = now;
  xSemaphoreGive(lock);
  return copy;
}

size_t copySamples(uint32_t from, Sample* out, size_t max) {
  xSemaphoreTake(lock, portMAX_DELAY);
  const size_t count = from < now.samples ? min(static_cast<size_t>(now.samples - from), max) : 0;
  if (count) memcpy(out, samples + from, count * sizeof(Sample));
  xSemaphoreGive(lock);
  return count;
}

void reset() {
  xSemaphoreTake(lock, portMAX_DELAY);
  clear();
  xSemaphoreGive(lock);
}

}  // namespace ride_log
