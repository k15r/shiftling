// OpenBikeControl controller over Wi-Fi (mDNS + TCP), so that training apps such
// as MyWhoosh receive the Ride's buttons.
// Spec (MIT): https://github.com/OpenBikeControl/openbikecontrol-protocol
#pragma once

#include <stdint.h>

namespace obc {

enum Action : uint8_t {
  kUp = 0x10,
  kDown = 0x11,
  kSelect = 0x14,
  kBack = 0x15,
  kMenu = 0x16,
  kSteerLeft = 0x18,
  kSteerRight = 0x19,
  kCamera = 0x40,
};

void begin();

// Reports the current state of all actions; only changes are sent. Meant to be
// called from a single task and never blocks.
void update(bool up, bool down, bool select, bool back, bool menu, bool camera, bool steerLeft, bool steerRight);

// Tells apps which gear (1-based) we are in, for display only.
void setGear(int gear);

void setBattery(int percent);  // -1 = unknown

int connectedApps();

}  // namespace obc
