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

// Extracts protobuf field 1 (varint bitmap) from a keypad message.
// On the wire a 0 bit means pressed; `pressed` is returned with 1 = pressed.
inline bool parseKeypad(const uint8_t* data, size_t len, uint32_t& pressed) {
  if (len < 3 || data[0] != kMsgKeypad || data[1] != 0x08) return false;
  uint64_t value = 0;
  int shift = 0;
  for (size_t i = 2; i < len && shift < 64; ++i, shift += 7) {
    value |= static_cast<uint64_t>(data[i] & 0x7F) << shift;
    if (!(data[i] & 0x80)) {
      pressed = ~static_cast<uint32_t>(value);
      return true;
    }
  }
  return false;
}

}  // namespace zwift_ride
