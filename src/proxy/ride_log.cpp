#include "ride_log.h"

#include <Arduino.h>
#include <time.h>

#include "ride_store.h"

namespace ride_log {
namespace {

constexpr size_t kMaxSamples = 8 * 3600;
// Coasting without pedalling is normal, but a parked bike must not roll on.
constexpr float kMaxCoastSeconds = 90;
constexpr uint32_t kNewRideAfterMs = 30 * 60 * 1000;
constexpr uint32_t kSaveEverySeconds = 60;
constexpr float kSaveAfterCoasting = 5;  // the board may lose power right after a ride

SemaphoreHandle_t lock = nullptr;
Sample* samples = nullptr;
Totals now = {};
float elevationM = 0;
float coastSeconds = 0;
uint32_t lastMovingMs = 0;
uint32_t startedMs = 0;
uint32_t saved = 0;  // samples already in flash
bool saveFailed = false;  // any part of this ride
Ended ended = {};
enum Request { kNone, kStart, kEnd };
volatile Request request = kNone;

void clear() {
  const uint32_t id = now.rideId;
  now = {};
  now.rideId = id + 1;
  elevationM = 0;
  coastSeconds = 0;
  saved = 0;
  saveFailed = false;
}

// Writing takes a while, so it happens without the lock. Only this task adds or
// removes samples.
void save() {
  if (!samples || (!now.training && now.samples < ride_store::kMinSeconds) || saved == now.samples) return;
  const time_t clock = time(nullptr);
  const uint32_t startedAt = clock > 1700000000 ? clock - (millis() - startedMs) / 1000 : 0;
  // After a failure the samples are skipped: a retry would store them twice.
  if (!ride_store::append(samples + saved, now.samples - saved, startedAt, now.training)) saveFailed = true;
  saved = now.samples;
}

void finish() {
  save();
  ride_store::close();
  xSemaphoreTake(lock, portMAX_DELAY);
  // Without a single sample there was nothing to save.
  if (now.training) ended = {ended.count + 1, now.seconds, now.distanceM, now.samples > 0 && !saveFailed};
  clear();
  xSemaphoreGive(lock);
}

}  // namespace

void begin() {
  lock = xSemaphoreCreateMutex();
  samples = static_cast<Sample*>(ps_malloc(kMaxSamples * sizeof(Sample)));
  now.rideId = esp_random() & 0x3FFFFFFF;  // differs after a reboot
}

void tick(const Input& in, float dt) {
  const bool pedalling = in.powerW > 0 || in.cadence > 0;
  const Request wanted = request;
  request = kNone;
  const bool change = wanted != kNone && (wanted == kStart) != now.training;
  // A training lasts until the rider ends it, whatever the breaks.
  if (change || (pedalling && !now.training && now.seconds && millis() - lastMovingMs > kNewRideAfterMs)) finish();
  xSemaphoreTake(lock, portMAX_DELAY);
  if (change) now.training = wanted == kStart;
  if (!now.seconds) startedMs = millis();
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
  if (now.samples - saved >= kSaveEverySeconds || coastSeconds >= kSaveAfterCoasting) save();
}

Totals totals() {
  xSemaphoreTake(lock, portMAX_DELAY);
  const Totals copy = now;
  xSemaphoreGive(lock);
  return copy;
}

Ended lastTraining() {
  xSemaphoreTake(lock, portMAX_DELAY);
  const Ended copy = ended;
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

void setTraining(bool on) { request = on ? kStart : kEnd; }

}  // namespace ride_log
