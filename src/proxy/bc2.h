// Presents us as a CYCPLUS BC2 shifter over Bluetooth, which MyWhoosh can pair as
// a steering device. Only long presses are sent, which steer and are said to
// choose the way at junctions. Short ones would shift in the app.
#pragma once

#include <stdint.h>

class NimBLEServer;

namespace bc2 {

extern const char kServiceUuid[];

void addService(NimBLEServer* server);  // call before the server starts
void loop();                            // greets an app that has just subscribed

// Returns false if no app listens. Call from Bluetooth callbacks only.
bool update(bool left, bool right);

bool listening();
void linkClosed(uint16_t link);

}  // namespace bc2
