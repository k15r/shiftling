// Zwift Ride controller messages.
//
// Unofficial protocol facts, to be verified on our hardware:
//  - https://www.makinolo.com/blog/2024/07/26/zwift-ride-protocol/
//  - button bit positions cross-checked against github.com/jonasbark/swiftcontrol
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace zwift_ride {

constexpr uint16_t kManufacturerId = 0x094A;
constexpr uint8_t kDeviceIdLeft = 0x08;  // relays the right controller's buttons too

constexpr uint8_t kMsgKeypad = 0x23;

struct Button {
  uint32_t mask;
  const char* name;
};

constexpr Button kButtons[] = {
    {0x00001, "LEFT"},          {0x00002, "UP"},
    {0x00004, "RIGHT"},         {0x00008, "DOWN"},
    {0x00010, "A"},             {0x00020, "B"},
    {0x00040, "Y"},             {0x00080, "Z"},
    {0x00100, "SHIFT_UP_L"},    {0x00200, "SHIFT_DOWN_L"},
    {0x00400, "POWERUP_L"},     {0x00800, "ONOFF_L"},
    {0x01000, "SHIFT_UP_R"},    {0x02000, "SHIFT_DOWN_R"},
    {0x04000, "POWERUP_R"},     {0x08000, "ONOFF_R"},
};

constexpr int kAnalogCount = 4;  // 0 = left paddle, 1 = right paddle, 2 and 3 unused

struct Keypad {
  uint32_t pressed = 0;  // 1 = pressed (inverted from the wire format)
  int analog[kAnalogCount] = {0, 0, 0, 0};  // about -100..100, 0 = at rest
};

// Reads one protobuf varint at `pos` and advances it. False if truncated.
inline bool readVarint(const uint8_t* data, size_t len, size_t& pos, uint64_t& value) {
  value = 0;
  for (int shift = 0; pos < len && shift < 64; shift += 7) {
    const uint8_t byte = data[pos++];
    value |= static_cast<uint64_t>(byte & 0x7F) << shift;
    if (!(byte & 0x80)) return true;
  }
  return false;
}

// Keypad message, as observed on Ride firmware 1.1.0:
//   0x23, field 1 varint = button bitmap (0 bit = pressed),
//   field 3 repeated { field 1 = analog id, field 2 = zigzag value }
inline bool parseKeypad(const uint8_t* data, size_t len, Keypad& out) {
  if (len < 3 || data[0] != kMsgKeypad) return false;
  bool haveButtons = false;
  size_t pos = 1;
  while (pos < len) {
    uint64_t tag, value;
    if (!readVarint(data, len, pos, tag) || !readVarint(data, len, pos, value)) return false;
    if (tag == 0x08) {
      out.pressed = ~static_cast<uint32_t>(value);
      haveButtons = true;
    } else if ((tag & 7) == 2) {  // length-delimited: value is the length
      if (value > len - pos) return false;
      const size_t end = pos + static_cast<size_t>(value);
      if (tag == 0x1A) {
        uint64_t id = 0, raw = 0;
        while (pos < end) {
          uint64_t innerTag, innerValue;
          if (!readVarint(data, end, pos, innerTag) || !readVarint(data, end, pos, innerValue)) return false;
          if (innerTag == 0x08) id = innerValue;
          if (innerTag == 0x10) raw = innerValue;
        }
        if (id < kAnalogCount) {
          out.analog[id] = static_cast<int>(raw >> 1) ^ -static_cast<int>(raw & 1);
        }
      }
      pos = end;
    } else if ((tag & 7) != 0) {
      return false;
    }
  }
  return haveButtons;
}

}  // namespace zwift_ride
