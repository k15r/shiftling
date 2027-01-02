// Keeps rides in flash: one file each, with a start time and the samples. When
// space runs out, the oldest ride goes.
#pragma once

#include <WebServer.h>

#include "ride_log.h"

namespace ride_store {

constexpr uint32_t kMinSeconds = 300;  // shorter rides are not kept, unless a training

void begin();

// Called from the ride task only. append() opens a new file if none is open;
// startedAt is in Unix time, 0 if the clock was not set yet.
bool append(const ride_log::Sample* samples, size_t count, uint32_t startedAt, bool training);
void close();

// GET /api/rides, GET /api/ride.fit?id=N, POST /api/ride/delete id=N
void addRoutes(WebServer& server);

}  // namespace ride_store
