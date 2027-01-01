// Writes a ride as a FIT activity file, the format Strava, Garmin and others
// import. Message and field numbers are those of the public FIT profile.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <initializer_list>

namespace fit {

struct Summary {
  uint32_t startUnix;
  uint32_t seconds;
  uint32_t distanceDm;
  uint16_t averageW;
  uint16_t maxW;
  uint16_t climbM;
};

struct Record {
  uint32_t distanceDm;
  int16_t elevationDm;
  uint16_t speedMmS;
  uint16_t powerW;
  int16_t gradeX100;
  uint8_t cadence;
};

// Sink: void(const uint8_t* data, size_t length)
template <typename Sink>
class Writer {
 public:
  explicit Writer(Sink sink) : sink_(sink) {}

  static size_t fileSize(uint32_t records) { return kHeader + dataSize(records) + 2; }

  void begin(const Summary& s) {
    s_ = s;
    start_ = s.startUnix - kEpoch;
    u8(kHeader), u8(0x20), u16(2140), u32(dataSize(s.seconds));
    for (char c : {'.', 'F', 'I', 'T'}) u8(c);
    u16(crc_);
    crc_ = 0;  // the closing checksum covers header and data, which cancels to this

    define(0, 0, {{0, kEnum}, {1, kU16}, {2, kU16}, {3, kU32z}, {4, kU32}});
    u8(0), u8(4), u16(255), u16(0), u32(1), u32(start_);
    define(1, 21, {{253, kU32}, {0, kEnum}, {1, kEnum}});
    u8(1), u32(start_), u8(0), u8(0);  // timer starts
    define(2, 20, {{253, kU32}, {5, kU32}, {2, kU16}, {6, kU16}, {7, kU16}, {9, kS16}, {4, kU8}});
  }

  void record(uint32_t second, const Record& r) {
    const int32_t altitude = r.elevationDm / 2 + 2500;  // 0.2 m steps from -500 m
    u8(2), u32(start_ + second), u32(r.distanceDm * 10), u16(altitude < 0 ? 0 : altitude);
    u16(r.speedMmS), u16(r.powerW), u16(static_cast<uint16_t>(r.gradeX100)), u8(r.cadence);
  }

  void end() {
    const uint32_t stop = start_ + s_.seconds, ms = s_.seconds * 1000, cm = s_.distanceDm * 10;
    u8(1), u32(stop), u8(0), u8(4);  // timer stops
    define(3, 19, {{253, kU32}, {2, kU32}, {7, kU32}, {8, kU32}, {9, kU32}, {19, kU16}, {20, kU16}, {21, kU16}, {0, kEnum}, {1, kEnum}});
    u8(3), u32(stop), u32(start_), u32(ms), u32(ms), u32(cm), u16(s_.averageW), u16(s_.maxW), u16(s_.climbM), u8(9), u8(1);
    define(4, 18, {{253, kU32}, {2, kU32}, {7, kU32}, {8, kU32}, {9, kU32}, {20, kU16}, {21, kU16}, {22, kU16}, {25, kU16}, {26, kU16}, {0, kEnum}, {1, kEnum}, {5, kEnum}, {6, kEnum}});
    u8(4), u32(stop), u32(start_), u32(ms), u32(ms), u32(cm), u16(s_.averageW), u16(s_.maxW), u16(s_.climbM), u16(0), u16(1);
    u8(8), u8(1), u8(2), u8(6);  // cycling, indoor
    define(5, 34, {{253, kU32}, {0, kU32}, {1, kU16}, {2, kEnum}, {3, kEnum}, {4, kEnum}});
    u8(5), u32(stop), u32(ms), u16(1), u8(0), u8(26), u8(1);
    u16(crc_);
    flush();
  }

 private:
  static constexpr uint32_t kEpoch = 631065600;  // FIT counts from 1989-12-31
  static constexpr size_t kHeader = 14;
  enum Type : uint8_t { kEnum = 0x00, kU8 = 0x02, kS16 = 0x83, kU16 = 0x84, kU32 = 0x86, kU32z = 0x8C };
  struct Field {
    uint8_t number;
    Type type;
  };

  static size_t dataSize(uint32_t records) {
    const size_t definitions = 6 * 6 + 3 * (5 + 3 + 7 + 10 + 14 + 6);
    const size_t messages = 14 + 2 * 7 + 29 + 35 + 14;
    return definitions + messages + records * 18;
  }

  void define(uint8_t local, uint16_t message, std::initializer_list<Field> fields) {
    u8(0x40 | local), u8(0), u8(0), u16(message), u8(fields.size());
    for (const Field& f : fields) {
      u8(f.number), u8(f.type == kU32 || f.type == kU32z ? 4 : f.type == kU16 || f.type == kS16 ? 2 : 1), u8(f.type);
    }
  }

  void u8(uint8_t v) {
    crc_ ^= v;
    for (int i = 0; i < 8; ++i) crc_ = crc_ & 1 ? (crc_ >> 1) ^ 0xA001 : crc_ >> 1;
    buffer_[used_++] = v;
    if (used_ == sizeof(buffer_)) flush();
  }
  void u16(uint16_t v) { u8(v & 0xFF), u8(v >> 8); }
  void u32(uint32_t v) { u16(v & 0xFFFF), u16(v >> 16); }
  void flush() {
    if (used_) sink_(buffer_, used_);
    used_ = 0;
  }

  Sink sink_;
  Summary s_ = {};
  uint32_t start_ = 0;
  uint16_t crc_ = 0;
  uint8_t buffer_[1024];
  size_t used_ = 0;
};

}  // namespace fit
