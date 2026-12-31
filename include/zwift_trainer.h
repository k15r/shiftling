// Zwift trainer commands (message 0x04, written to 00000003-19ca-...).
//
// Unofficial protocol facts, being verified on our KICKR CORE 2 (fw 3.6.36):
//  - https://www.makinolo.com/blog/2024/10/20/zwift-trainer-protocol/
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace zwift_trainer {

constexpr size_t kMaxCommand = 32;

// Air and rolling resistance that Zwift is reported to always send.
constexpr uint32_t kCwa = 5100;  // 0.51, scaled by 10000
constexpr uint32_t kCrr = 400;   // 0.004, scaled by 100000

inline size_t putVarint(uint8_t* out, size_t pos, uint32_t value) {
  while (value >= 0x80) {
    out[pos++] = static_cast<uint8_t>(value) | 0x80;
    value >>= 7;
  }
  out[pos++] = static_cast<uint8_t>(value);
  return pos;
}

inline uint32_t zigzag(int32_t value) {
  return (static_cast<uint32_t>(value) << 1) ^ static_cast<uint32_t>(value >> 31);
}

// Road simulation: field 4 { wind = 1, incline x100 = 2, CWa = 3, Crr = 4 }.
inline size_t encodeSimulation(uint8_t (&out)[kMaxCommand], int32_t inclineX100) {
  size_t end = 3;
  out[end++] = 0x08;
  end = putVarint(out, end, 0);
  out[end++] = 0x10;
  end = putVarint(out, end, zigzag(inclineX100));
  out[end++] = 0x18;
  end = putVarint(out, end, kCwa);
  out[end++] = 0x20;
  end = putVarint(out, end, kCrr);
  out[0] = 0x04;
  out[1] = 0x22;
  out[2] = static_cast<uint8_t>(end - 3);
  return end;
}

// Virtual gear: field 5 { gear ratio x10000 = 2 }.
inline size_t encodeGear(uint8_t (&out)[kMaxCommand], uint32_t ratioX10000) {
  size_t end = 3;
  out[end++] = 0x10;
  end = putVarint(out, end, ratioX10000);
  out[0] = 0x04;
  out[1] = 0x2A;
  out[2] = static_cast<uint8_t>(end - 3);
  return end;
}

}  // namespace zwift_trainer
