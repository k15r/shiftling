// Automatic shifting: keeps the cadence near the one the rider had when switching
// it on. Only decides; the caller owns the gear. Call update() about every 100 ms,
// also while off, so that the cadence is known when it is switched on.
#pragma once

#include <math.h>
#include <stdint.h>

class AutoShift {
 public:
  // Takes the current cadence as the target. False if the rider is not pedalling.
  bool switchOn(uint32_t nowMs) {
    if (fast_ < kMinTarget) return false;
    target_ = fast_;
    offSinceMs_ = nowMs;
    waitUntilMs_ = nowMs;
    return true;
  }
  void switchOff() { target_ = 0; }
  void adjust(float rpm) {
    if (on()) target_ = fminf(fmaxf(target_ + rpm, kMinTarget), kMaxTarget);
  }
  bool on() const { return target_ > 0; }
  float target() const { return target_; }
  float cadence() const { return fast_; }  // smoothed

  // The rider shifted: leave the gear alone for a while.
  void riderShifted(uint32_t nowMs) { wait(nowMs, 5000); }

  // Returns the gear to use, often the same. Ratios ascend.
  int update(float cadence, int powerW, int gear, const uint32_t* ratios, int count, uint32_t nowMs) {
    const float dt = fminf((nowMs - lastMs_) / 1000.0f, 1.0f);
    lastMs_ = nowMs;
    // Coasting or stopped: start afresh once the rider pedals again.
    if (cadence < kMinCadence || powerW < kMinPowerW) {
      fast_ = slow_ = cadence;
      wait(nowMs, 2000);
      return gear;
    }
    fast_ += (cadence - fast_) * (1 - expf(-dt / 0.7f));
    slow_ += (cadence - slow_) * (1 - expf(-dt / 1.7f));
    if (!on()) return gear;

    // At the same power, cadence times ratio stays the same. So this is how far the
    // ratio is off, and the steps to the neighbours can be compared with it.
    const float off = logf(fast_ / target_);
    const int direction = off > 0 ? 1 : -1;
    const int next = gear + direction;
    const float trend = (fast_ - slow_) * direction;  // > 0: getting worse
    const bool possible = next >= 0 && next < count;
    // Well over half a step, or two gears would take turns.
    const bool worthIt = possible && fabsf(off) > fmaxf(0.05f, 0.8f * step(ratios, gear, next));
    if (!worthIt || direction != lastDirection_ || trend < -0.5f) {
      lastDirection_ = direction;
      offSinceMs_ = nowMs;
      return gear;
    }
    // Too hard a gear on a climb is worse than spinning for a moment.
    const uint32_t patienceMs = direction < 0 ? 800 : 1500;
    if (nowMs - offSinceMs_ < patienceMs || static_cast<int32_t>(nowMs - waitUntilMs_) < 0) return gear;

    int best = next;
    while (best + direction >= 0 && best + direction < count && (best - gear) * direction < kMaxGearsAtOnce &&
           fabsf(off) > step(ratios, gear, best) + 0.5f * step(ratios, best, best + direction)) {
      best += direction;
    }
    wait(nowMs, direction < 0 ? 1500 : 2000);  // the legs need time to follow
    return best;
  }

 private:
  static constexpr float kMinTarget = 40, kMaxTarget = 130, kMinCadence = 25;
  static constexpr int kMinPowerW = 20;
  static constexpr int kMaxGearsAtOnce = 3;

  static float step(const uint32_t* ratios, int a, int b) {
    return fabsf(logf(static_cast<float>(ratios[b]) / ratios[a]));
  }
  void wait(uint32_t nowMs, uint32_t ms) {
    waitUntilMs_ = nowMs + ms;
    offSinceMs_ = nowMs;
  }

  float target_ = 0, fast_ = 0, slow_ = 0;
  int lastDirection_ = 0;
  uint32_t lastMs_ = 0, offSinceMs_ = 0, waitUntilMs_ = 0;
};
