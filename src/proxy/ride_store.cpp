#include "ride_store.h"

#include <Arduino.h>
#include <LittleFS.h>
#include <time.h>

#include <algorithm>
#include <vector>

#include "../common/remote.h"
#include "fit.h"

namespace ride_store {
namespace {

using ride_log::Sample;

constexpr uint32_t kMagic = 0x31524853;          // "SHR1"
constexpr uint32_t kTrainingMagic = 0x31544853;  // "SHT1", otherwise the same
constexpr size_t kKeepFree = 250 * 1024;

struct Header {
  uint32_t magic;
  uint32_t startUnix;
};

bool mounted = false;
volatile int openId = 0;  // the ride being recorded, 0 = none

String pathOf(int id, const char* ending = "ride") {
  char buf[32];
  snprintf(buf, sizeof(buf), "/rides/%06d.%s", id, ending);
  return buf;
}

// Oldest first.
std::vector<int> ids() {
  std::vector<int> out;
  File dir = LittleFS.open("/rides");
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    const String name = f.name();
    if (name.endsWith(".ride")) out.push_back(name.substring(name.lastIndexOf('/') + 1).toInt());
  }
  std::sort(out.begin(), out.end());
  return out;
}

void removeRide(int id) {
  LittleFS.remove(pathOf(id));
  if (LittleFS.exists(pathOf(id, "sum"))) LittleFS.remove(pathOf(id, "sum"));
}

void makeRoom() {
  for (const int id : ids()) {
    if (LittleFS.totalBytes() - LittleFS.usedBytes() >= kKeepFree) return;
    if (id == openId) continue;
    remote::logf("[%lu] RIDES flash is full, deleting ride %d\n", millis(), id);
    removeRide(id);
  }
}

bool isTraining(int id) {
  File f = LittleFS.open(pathOf(id));
  uint32_t magic = 0;
  return f && f.read(reinterpret_cast<uint8_t*>(&magic), sizeof(magic)) == sizeof(magic) && magic == kTrainingMagic;
}

// Calls visit(second, sample) for every sample.
template <typename Visit>
bool readRide(int id, uint32_t& startUnix, Visit visit) {
  File f = LittleFS.open(pathOf(id));
  Header header;
  if (!f || f.read(reinterpret_cast<uint8_t*>(&header), sizeof(header)) != sizeof(header) ||
      (header.magic != kMagic && header.magic != kTrainingMagic)) {
    return false;
  }
  startUnix = header.startUnix;
  Sample part[64];
  uint32_t second = 0;
  for (;;) {
    const size_t count = f.read(reinterpret_cast<uint8_t*>(part), sizeof(part)) / sizeof(Sample);
    for (size_t i = 0; i < count; ++i) visit(second++, part[i]);
    if (count < 64) return true;
  }
}

// Reading a whole ride takes a moment, so the result of a finished one is kept.
bool summarize(int id, fit::Summary& out) {
  const String cache = pathOf(id, "sum");
  if (id != openId && LittleFS.exists(cache)) {
    File f = LittleFS.open(cache);
    if (f.read(reinterpret_cast<uint8_t*>(&out), sizeof(out)) == sizeof(out)) return true;
  }
  out = {};
  uint64_t joules = 0;
  float climbDm = 0;
  int last = 0;
  const bool finished = id != openId;
  const bool ok = readRide(id, out.startUnix, [&](uint32_t second, const Sample& s) {
    const int watts = max<int>(s.powerW, 0);
    joules += watts;
    out.maxW = max<int>(out.maxW, watts);
    if (second && s.elevationDm > last) climbDm += s.elevationDm - last;
    last = s.elevationDm;
    out.distanceDm = s.distanceDm;
    out.seconds = second + 1;
  });
  if (!ok || !out.seconds) return false;
  out.averageW = joules / out.seconds;
  out.climbM = climbDm / 10;
  if (finished) {
    File f = LittleFS.open(cache, "w");
    if (f) f.write(reinterpret_cast<const uint8_t*>(&out), sizeof(out));
  }
  return true;
}

void handleList(WebServer& server) {
  std::string json = "{\"rides\":[";
  bool first = true;
  std::vector<int> all = ids();
  for (auto it = all.rbegin(); it != all.rend(); ++it) {  // newest first
    fit::Summary s;
    if (!summarize(*it, s)) continue;
    char buf[200];
    snprintf(buf, sizeof(buf),
             "%s{\"id\":%d,\"start\":%lu,\"seconds\":%lu,\"distance\":%lu,\"climb\":%u,\"average\":%u,\"max\":%u,"
             "\"open\":%s,\"training\":%s}",
             first ? "" : ",", *it, static_cast<unsigned long>(s.startUnix), static_cast<unsigned long>(s.seconds),
             static_cast<unsigned long>(s.distanceDm / 10), s.climbM, s.averageW, s.maxW,
             *it == openId ? "true" : "false", isTraining(*it) ? "true" : "false");
    json += buf;
    first = false;
  }
  const size_t total = mounted ? LittleFS.totalBytes() : 0, used = mounted ? LittleFS.usedBytes() : 0;
  json += "],\"total\":" + std::to_string(total) + ",\"used\":" + std::to_string(used) + "}";
  server.send(200, "application/json", json.c_str());
}

void handleFit(WebServer& server) {
  const int id = server.arg("id").toInt();
  fit::Summary summary;
  if (!LittleFS.exists(pathOf(id)) || !summarize(id, summary)) return server.send(404, "text/plain", "not found\n");
  const uint32_t records = summary.seconds;  // a running ride may grow meanwhile
  if (!summary.startUnix) summary.startUnix = 1735689600;  // unknown: 2025-01-01

  const time_t start = summary.startUnix;
  char name[72];
  strftime(name, 48, "attachment; filename=\"shiftling-%Y-%m-%d", gmtime(&start));
  snprintf(name + strlen(name), sizeof(name) - strlen(name), "-%d.fit\"", id);
  server.sendHeader("Content-Disposition", name);
  auto sink = [&server](const uint8_t* data, size_t length) {
    server.sendContent(reinterpret_cast<const char*>(data), length);
  };
  using Writer = fit::Writer<decltype(sink)>;
  server.setContentLength(Writer::fileSize(records));
  server.send(200, "application/octet-stream", "");

  static Writer* writer = nullptr;  // too large for the stack; web task only
  delete writer;
  writer = new Writer(sink);
  writer->begin(summary);
  uint32_t history[5] = {};  // distance over the last 5 s gives the speed
  uint32_t unused;
  readRide(id, unused, [&](uint32_t second, const Sample& s) {
    if (second >= records) return;
    const uint32_t before = second >= 5 ? history[second % 5] : 0;
    const uint32_t span = second >= 5 ? 5 : second + 1;
    history[second % 5] = s.distanceDm;
    writer->record(second, {s.distanceDm, s.elevationDm, static_cast<uint16_t>((s.distanceDm - before) * 100 / span),
                            static_cast<uint16_t>(max<int>(s.powerW, 0)), s.gradeX100, s.cadence});
  });
  writer->end();
}

void handleDelete(WebServer& server) {
  if (!remote::requireOwnPage(server)) return;
  const int id = server.arg("id").toInt();
  if (id == openId) return server.send(409, "text/plain; charset=utf-8", "Diese Fahrt läuft noch.");
  if (!LittleFS.exists(pathOf(id))) return server.send(404, "text/plain; charset=utf-8", "Die Fahrt gibt es nicht.");
  removeRide(id);
  server.send(200, "text/plain", "ok");
}

}  // namespace

void begin() {
  mounted = LittleFS.begin(true);  // formats the partition on the first start
  if (mounted && !LittleFS.exists("/rides")) LittleFS.mkdir("/rides");
  if (!mounted) remote::logf("RIDES flash not usable, rides are not saved\n");
  else remote::logf("RIDES %u stored, %u of %u KB used\n", ids().size(), LittleFS.usedBytes() / 1024, LittleFS.totalBytes() / 1024);
}

bool append(const Sample* samples, size_t count, uint32_t startedAt, bool training) {
  if (!mounted) return false;
  makeRoom();
  int id = openId;
  const bool isNew = !id;
  if (isNew) {
    const std::vector<int> all = ids();
    id = all.empty() ? 1 : all.back() + 1;
    openId = id;
  }
  File f = LittleFS.open(pathOf(id), "a");
  bool ok = static_cast<bool>(f);
  if (ok && isNew) {
    const Header header = {training ? kTrainingMagic : kMagic, startedAt};
    ok = f.write(reinterpret_cast<const uint8_t*>(&header), sizeof(header)) == sizeof(header);
  }
  ok = ok && f.write(reinterpret_cast<const uint8_t*>(samples), count * sizeof(Sample)) == count * sizeof(Sample);
  if (f) f.close();
  if (isNew || !ok) remote::logf("[%lu] RIDES saving ride %d: %s\n", millis(), id, ok ? "ok" : "FAILED");
  return ok;
}

void close() {
  if (openId) remote::logf("[%lu] RIDES ride %d finished\n", millis(), int(openId));
  openId = 0;
}

void addRoutes(WebServer& server) {
  server.on("/api/rides", HTTP_GET, [&server] { handleList(server); });
  server.on("/api/ride.fit", HTTP_GET, [&server] { handleFit(server); });
  server.on("/api/ride/delete", HTTP_POST, [&server] { handleDelete(server); });
}

}  // namespace ride_store
