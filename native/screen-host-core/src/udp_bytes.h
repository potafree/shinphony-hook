// Big-endian readers and writers for the UDP media wire format.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace shs::udp::bytes {

inline void Put16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}
inline void Put32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}
inline void Put64(uint8_t* p, uint64_t v) {
  Put32(p, static_cast<uint32_t>(v >> 32));
  Put32(p + 4, static_cast<uint32_t>(v));
}
inline uint16_t Get16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
inline uint32_t Get32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
inline uint64_t Get64(const uint8_t* p) { return (static_cast<uint64_t>(Get32(p)) << 32) | Get32(p + 4); }

// Appends big-endian fields to a byte vector.
class Writer {
 public:
  explicit Writer(std::vector<uint8_t>& out) : out_(out) {}
  void U8(uint8_t v) { out_.push_back(v); }
  void U16(uint16_t v) {
    uint8_t b[2];
    Put16(b, v);
    out_.insert(out_.end(), b, b + 2);
  }
  void U32(uint32_t v) {
    uint8_t b[4];
    Put32(b, v);
    out_.insert(out_.end(), b, b + 4);
  }
  void U64(uint64_t v) {
    uint8_t b[8];
    Put64(b, v);
    out_.insert(out_.end(), b, b + 8);
  }
  void Raw(const uint8_t* p, size_t n) {
    if (n) out_.insert(out_.end(), p, p + n);
  }

 private:
  std::vector<uint8_t>& out_;
};

// Reads big-endian fields; any read past the end sets failed().
class Reader {
 public:
  Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  bool Need(size_t k) {
    if (failed_ || n_ - off_ < k) {
      failed_ = true;
      return false;
    }
    return true;
  }
  uint8_t U8() { return Need(1) ? p_[off_++] : 0; }
  uint16_t U16() {
    if (!Need(2)) return 0;
    const uint16_t v = Get16(p_ + off_);
    off_ += 2;
    return v;
  }
  uint32_t U32() {
    if (!Need(4)) return 0;
    const uint32_t v = Get32(p_ + off_);
    off_ += 4;
    return v;
  }
  uint64_t U64() {
    if (!Need(8)) return 0;
    const uint64_t v = Get64(p_ + off_);
    off_ += 8;
    return v;
  }
  const uint8_t* Raw(size_t k) {
    if (!Need(k)) return nullptr;
    const uint8_t* r = p_ + off_;
    off_ += k;
    return r;
  }
  bool failed() const { return failed_; }
  size_t offset() const { return off_; }
  size_t remaining() const { return n_ - off_; }

 private:
  const uint8_t* p_;
  size_t n_;
  size_t off_ = 0;
  bool failed_ = false;
};

}  // namespace shs::udp::bytes
