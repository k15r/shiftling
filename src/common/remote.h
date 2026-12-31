// Logging to USB serial and to a PSRAM ring buffer that is readable over Wi-Fi,
// plus firmware updates over Wi-Fi.
//
//   GET  /            live status page (no token, read-only)
//   GET  /log?from=N   log text from absolute offset N; X-Next = next offset
//   POST /update       multipart firmware image, reboots on success
//
// /log and /update need the X-Token header (REMOTE_TOKEN in secrets.h).
#pragma once

#include <string>

namespace remote {

void begin();  // starts logging and, if an SSID is configured, Wi-Fi
void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
bool wifiConnected();
bool servicesStarted();  // true once mDNS and the web server are up

// Supplies the plain text shown on the status page. Called from the web task.
void setStatusProvider(std::string (*provider)());

}  // namespace remote
