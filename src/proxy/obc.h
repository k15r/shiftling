// OpenBikeControl controller over Wi-Fi (mDNS + TCP) and Bluetooth, so that
// training apps receive the Ride's buttons. An app connected both ways gets each
// message twice, which is harmless: messages carry states, not clicks.
// Spec (MIT): https://github.com/OpenBikeControl/openbikecontrol-protocol
#pragma once

#include <stdint.h>

class NimBLEServer;

namespace obc {

// Actions of the specification that a key can have. Shifting is left out: gears
// stay with us, so nothing can shift twice.
constexpr uint8_t kActions[] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x30, 0x31,
                                0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x40};
constexpr int kActionCount = sizeof(kActions);
constexpr uint8_t kNavLeft = 0x12, kNavRight = 0x13, kSteerLeft = 0x18, kSteerRight = 0x19;

void begin();

// Adds the Bluetooth service. Call before the server starts.
void addBleService(NimBLEServer* server);
extern const char kBleServiceUuid[];

// Call when a Bluetooth link closes, so that it no longer counts as listening.
void bleLinkClosed(uint16_t link);

// Takes the actions whose keys are held right now and sends what changed. Meant
// to be called from a single task and never blocks.
void update(const uint8_t* held, int count);

int connectedApps();     // both ways together

// What the connected app said about itself: its name and the actions it knows.
struct App {
  char name[33] = "";
  uint8_t actions[64] = {};
  int actionCount = 0;  // 0 = unknown, or all
};
App app();

int bluetoothApps();     // apps listening over Bluetooth

}  // namespace obc
