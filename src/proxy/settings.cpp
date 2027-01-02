#include "settings.h"

#include <Arduino.h>
#include <Preferences.h>

#include "obc.h"

namespace settings {
namespace {

Settings current;
SemaphoreHandle_t lock = nullptr;

std::string check(const Settings& s) {
  if (s.gearCount < 2 || s.gearCount > kMaxGears) return "Bitte 2 bis 30 Gänge angeben.";
  for (int i = 0; i < s.gearCount; ++i) {
    if (s.gears[i] < kMinRatio || s.gears[i] > kMaxRatio) return "Übersetzungen müssen zwischen 0,75 und 5,49 liegen.";
    if (i && s.gears[i] <= s.gears[i - 1]) return "Die Gänge müssen von leicht nach schwer aufsteigen.";
  }
  if (s.startGear < 1 || s.startGear > s.gearCount) return "Den Startgang gibt es nicht.";
  if (s.hillPercent < 0 || s.hillPercent > 100) return "Die Steigung muss zwischen 0 und 100 % liegen.";
  if (s.appPercent < 10 || s.appPercent > 100) return "Der Anteil der App muss zwischen 10 und 100 % liegen.";
  if (s.ftpWatts < 50 || s.ftpWatts > 600) return "FTP muss zwischen 50 und 600 W liegen.";
  if (s.riderKg < 30 || s.riderKg > 200) return "Das Gewicht muss zwischen 30 und 200 kg liegen.";
  for (int i = 0; i < 2 * kKeyCount; ++i) {
    const uint8_t key = i < kKeyCount ? s.keys[i] : s.longKeys[i - kKeyCount];
    if (key != kNothing && (key < kHarder || key > kTraining) && !memchr(obc::kActions, key, obc::kActionCount)) {
      return "Diese Tastenfunktion gibt es nicht.";
    }
  }
  return "";
}

}  // namespace

void begin() {
  lock = xSemaphoreCreateMutex();
  Preferences prefs;
  prefs.begin("rider", false);
  Settings stored;
  const size_t bytes = prefs.getBytesLength("gears");
  if (bytes >= 2 * sizeof(uint32_t) && bytes <= sizeof(stored.gears)) {
    prefs.getBytes("gears", stored.gears, sizeof(stored.gears));
    stored.gearCount = bytes / sizeof(uint32_t);
  }
  stored.startGear = prefs.getInt("start", stored.startGear);
  stored.hillPercent = prefs.getInt("hill", stored.hillPercent);
  stored.appPercent = prefs.getInt("appShare", stored.appPercent);
  stored.ftpWatts = prefs.getInt("ftp", stored.ftpWatts);
  stored.riderKg = prefs.getInt("kg", stored.riderKg);
  stored.vibrate = prefs.getBool("vibrate", stored.vibrate);
  stored.bc2 = prefs.getBool("bc2", stored.bc2);
  if (prefs.getBytesLength("keys") == sizeof(stored.keys)) {
    prefs.getBytes("keys", stored.keys, sizeof(stored.keys));
  } else if (prefs.isKey("arrowsNav") && !prefs.getBool("arrowsNav")) {  // an older setting
    stored.keys[0] = obc::kSteerLeft;
    stored.keys[2] = obc::kSteerRight;
  }
  if (prefs.getBytesLength("longKeys") == sizeof(stored.longKeys)) {
    prefs.getBytes("longKeys", stored.longKeys, sizeof(stored.longKeys));
  }
  prefs.end();
  if (check(stored).empty()) current = stored;
}

Settings get() {
  xSemaphoreTake(lock, portMAX_DELAY);
  const Settings copy = current;
  xSemaphoreGive(lock);
  return copy;
}

std::string set(const Settings& wanted) {
  const std::string problem = check(wanted);
  if (!problem.empty()) return problem;
  xSemaphoreTake(lock, portMAX_DELAY);
  current = wanted;
  xSemaphoreGive(lock);

  Preferences prefs;
  prefs.begin("rider", false);
  prefs.putBytes("gears", wanted.gears, wanted.gearCount * sizeof(uint32_t));
  prefs.putInt("start", wanted.startGear);
  prefs.putInt("hill", wanted.hillPercent);
  prefs.putInt("appShare", wanted.appPercent);
  prefs.putInt("ftp", wanted.ftpWatts);
  prefs.putInt("kg", wanted.riderKg);
  prefs.putBool("vibrate", wanted.vibrate);
  prefs.putBool("bc2", wanted.bc2);
  prefs.putBytes("keys", wanted.keys, sizeof(wanted.keys));
  prefs.putBytes("longKeys", wanted.longKeys, sizeof(wanted.longKeys));
  prefs.end();
  return "";
}

}  // namespace settings
