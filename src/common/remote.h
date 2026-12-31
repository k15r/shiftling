// Wi-Fi (including first-time setup), logging to USB serial and to a PSRAM ring
// buffer that is readable over Wi-Fi, and firmware updates over Wi-Fi.
//
//   GET  /               status page, unless the program registers its own
//   GET  /status         plain text status
//   GET  /wifi           choose the Wi-Fi network
//   GET  /api/wifi       connection state;  POST ssid, password: join a network
//   GET  /api/wifi/scan  visible networks (?start=1 begins a new scan)
//   POST /pair           makes the key for the two below, see tools/remote.py
//   GET  /log?from=N     log text from absolute offset N; X-Next = next offset
//   POST /update         multipart firmware image, reboots on success
//
// /log and /update need the key in the X-Token header. Each board makes its own;
// nothing secret is compiled in.
//
// Without a working network the board opens its own, "Shiftling-Setup". Holding
// the BOOT button for 3 s opens it too.
#pragma once

#include <WebServer.h>

#include <string>

namespace remote {

void begin();  // starts logging and Wi-Fi
void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
bool wifiConnected();
bool setupNetworkOpen();
bool servicesStarted();  // true once we are in a Wi-Fi network and mDNS is up

// Supplies the plain text shown on the status page. Called from the web task.
void setStatusProvider(std::string (*provider)());

// Lets the program add pages; they win over the built-in ones. Called once from
// the web task, as are all handlers. Set before begin().
void setRoutes(void (*addRoutes)(WebServer& server));

// Requests that change something must carry the X-Shiftling header. Browsers do
// not let other websites send it, so they cannot change settings behind our
// back. Answers the request and returns false if it is missing.
bool requireOwnPage(WebServer& server);

std::string jsonString(const std::string& text);  // quoted and escaped

}  // namespace remote
