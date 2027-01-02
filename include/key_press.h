// Tells short from long presses. A key without a long action acts at once and for
// as long as it is held. One with a long action has to wait: it acts as a short tap
// when let go early, or as a long press once held long enough.
#pragma once

#include <stdint.h>

class KeyPresses {
 public:
  // One bit per key. "New" only once per press, "held" for as long as it lasts.
  struct Result {
    uint32_t shortNew = 0, shortHeld = 0, longNew = 0, longHeld = 0;
  };

  // Call on every change and about every 20 ms.
  Result update(uint32_t pressed, uint32_t hasLong, uint32_t nowMs) {
    Result out;
    for (int i = 0; i < kKeys; ++i) {
      Key& key = keys_[i];
      const uint32_t bit = 1u << i;
      const bool down = pressed & bit;
      const int32_t lasted = nowMs - key.sinceMs;
      if (key.state == kTap && lasted >= kTapMs) key.state = kIdle;
      if (key.state == kWaiting && lasted >= kLongMs) {
        key.state = kLong;
        out.longNew |= bit;
      } else if (key.state == kWaiting && !down) {
        key = {kTap, nowMs};
        out.shortNew |= bit;
      } else if ((key.state == kShort || key.state == kLong) && !down) {
        key.state = kIdle;
      } else if ((key.state == kIdle || key.state == kTap) && down) {
        key = {hasLong & bit ? kWaiting : kShort, nowMs};
        if (key.state == kShort) out.shortNew |= bit;
      }
      if (key.state == kShort || key.state == kTap) out.shortHeld |= bit;
      if (key.state == kLong) out.longHeld |= bit;
    }
    return out;
  }

  // Forgets everything, without acting on presses that were still undecided.
  void clear() {
    for (Key& key : keys_) key = {};
  }

 private:
  static constexpr int kKeys = 18;
  static constexpr int32_t kLongMs = 700;
  static constexpr int32_t kTapMs = 150;  // how long an app sees a tap
  enum State : uint8_t { kIdle, kWaiting, kShort, kTap, kLong };
  struct Key {
    State state = kIdle;
    uint32_t sinceMs = 0;
    Key() = default;
    Key(State s, uint32_t ms) : state(s), sinceMs(ms) {}
  };
  Key keys_[kKeys];
};
