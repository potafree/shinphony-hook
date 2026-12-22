#include "screen_host/protocol.h"

#include <type_traits>

namespace shs::proto {

namespace {

class Writer {
 public:
  explicit Writer(uint8_t type) { out_ = {type, 0, 0, 0, 0}; }
  Writer& u8(uint8_t v) {
    out_.push_back(v);
    return *this;
  }
  Writer& u16(uint16_t v) {
    out_.push_back(static_cast<uint8_t>(v >> 8));
    out_.push_back(static_cast<uint8_t>(v));
    return *this;
  }
  Writer& u32(uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) out_.push_back(static_cast<uint8_t>(v >> s));
    return *this;
  }
  Writer& u64(uint64_t v) {
    for (int s = 56; s >= 0; s -= 8) out_.push_back(static_cast<uint8_t>(v >> s));
    return *this;
  }
  Writer& bytes(const uint8_t* data, size_t size) {
    out_.insert(out_.end(), data, data + size);
    return *this;
  }
  Writer& bytes(const Bytes& b) { return bytes(b.data(), b.size()); }
  Writer& str(const std::string& s) { return bytes(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
  Bytes done() {
    const size_t n = out_.size() - 5;
    out_[1] = static_cast<uint8_t>(n >> 24);
    out_[2] = static_cast<uint8_t>(n >> 16);
    out_[3] = static_cast<uint8_t>(n >> 8);
    out_[4] = static_cast<uint8_t>(n);
    return std::move(out_);
  }

 private:
  Bytes out_;
};

class PayloadReader {
 public:
  PayloadReader(const uint8_t* data, size_t size) : p_(data), end_(data + size) {}
  bool ok() const { return ok_; }
  size_t remaining() const { return static_cast<size_t>(end_ - p_); }
  uint8_t u8() { return static_cast<uint8_t>(take(1)); }
  uint16_t u16() { return static_cast<uint16_t>(take(2)); }
  uint32_t u32() { return static_cast<uint32_t>(take(4)); }
  uint64_t u64() { return take(8); }
  std::string str(size_t n) {
    if (remaining() < n || !ValidUtf8(p_, n)) {
      ok_ = false;
      p_ = end_;
      return {};
    }
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += n;
    return s;
  }

 private:
  uint64_t take(size_t n) {
    if (remaining() < n) {
      ok_ = false;
      p_ = end_;
      return 0;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v = (v << 8) | *p_++;
    return v;
  }
  const uint8_t* p_;
  const uint8_t* end_;
  bool ok_ = true;
};

// Decodes one payload; false when malformed. *known is false for a type this
// host does not know (skipped).
bool Decode(uint8_t type, const uint8_t* data, size_t size, ClientMessage* out, bool* known) {
  PayloadReader r(data, size);
  *known = true;
  switch (type) {
    case 0x01: {
      Hello h;
      h.version = r.u16();
      const uint16_t n = r.u16();
      h.token = r.str(n);
      h.maxWidth = r.u16();
      h.maxHeight = r.u16();
      *out = std::move(h);
      break;
    }
    case 0x10: {
      Pointer m;
      m.x = r.u16();
      m.y = r.u16();
      m.buttons = r.u8();
      *out = m;
      break;
    }
    case 0x11: {
      Scroll m;
      m.x = r.u16();
      m.y = r.u16();
      m.dx = static_cast<int16_t>(r.u16());
      m.dy = static_cast<int16_t>(r.u16());
      *out = m;
      break;
    }
    case 0x12: {
      Key m;
      m.keysym = r.u32();
      m.down = r.u8() != 0;
      *out = m;
      break;
    }
    case 0x13:
      *out = Clipboard{r.str(r.remaining())};
      break;
    case 0x14:
      *out = Text{r.str(r.remaining())};
      break;
    case 0x20:
      *out = KeyframeRequest{};
      break;
    case 0x21:
      *out = Ping{r.u64()};
      break;
    case 0x22: {
      Settings m;
      m.preset = r.u8();
      m.maxBitsPerSecond = r.u32();
      m.maxFps = r.u8();
      m.maxWidth = r.u16();
      m.maxHeight = r.u16();
      *out = m;
      break;
    }
    case 0x23:
      *out = Pause{};
      break;
    case 0x24:
      *out = Resume{};
      break;
    case 0x25: {
      RegionRequest m;
      m.x = r.u16();
      m.y = r.u16();
      m.width = r.u16();
      m.height = r.u16();
      *out = m;
      break;
    }
    case 0x26:
      *out = NetworkReport{r.u16()};
      break;
    case 0x27:
      *out = CaretWatch{r.u8() != 0};
      break;
    case 0x28: {
      UdpActivate m;
      m.sessionId = r.u64();
      m.generation = r.u16();
      m.probeNonce = r.u64();
      m.pathToken = r.u32();
      *out = m;
      break;
    }
    case 0x29: {
      UdpDeactivate m;
      m.sessionId = r.u64();
      m.lastDecodedFrameSeq = r.u32();
      m.reason = r.u8();
      *out = m;
      break;
    }
    case 0x2A: {
      TcpMediaFeedback m;
      m.lastDecodedFrameSeq = r.u32();
      m.ackedVideoBytes = r.u64();
      m.receivedKbps = r.u32();
      m.owdGradientUs = static_cast<int32_t>(r.u32());
      *out = m;
      break;
    }
    default:
      *known = false;
      return true;
  }
  return r.ok() && r.remaining() == 0;
}

}  // namespace

ReadStatus Reader::Feed(const uint8_t* data, size_t size, std::vector<ClientMessage>* out) {
  buffer_.insert(buffer_.end(), data, data + size);
  size_t pos = 0;
  ReadStatus status = ReadStatus::kOk;
  while (buffer_.size() - pos >= 5) {
    const uint8_t* b = buffer_.data() + pos;
    const size_t length = (size_t{b[1]} << 24) | (size_t{b[2]} << 16) | (size_t{b[3]} << 8) | b[4];
    if (length > maxPayload_) {
      status = ReadStatus::kTooLarge;
      break;
    }
    if (buffer_.size() - pos < 5 + length) break;
    ClientMessage m;
    bool known = false;
    if (!Decode(b[0], b + 5, length, &m, &known)) {
      status = ReadStatus::kMalformed;
      break;
    }
    if (known) out->push_back(std::move(m));
    pos += 5 + length;
  }
  buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(pos));
  return status;
}

Bytes EncodeClient(const ClientMessage& message) {
  return std::visit(
      [](const auto& m) -> Bytes {
        using T = std::decay_t<decltype(m)>;
        if constexpr (std::is_same_v<T, Hello>) {
          return Writer(0x01).u16(m.version).u16(static_cast<uint16_t>(m.token.size())).str(m.token)
              .u16(m.maxWidth).u16(m.maxHeight).done();
        } else if constexpr (std::is_same_v<T, Pointer>) {
          return Writer(0x10).u16(m.x).u16(m.y).u8(m.buttons).done();
        } else if constexpr (std::is_same_v<T, Scroll>) {
          return Writer(0x11).u16(m.x).u16(m.y).u16(static_cast<uint16_t>(m.dx)).u16(static_cast<uint16_t>(m.dy))
              .done();
        } else if constexpr (std::is_same_v<T, Key>) {
          return Writer(0x12).u32(m.keysym).u8(m.down ? 1 : 0).done();
        } else if constexpr (std::is_same_v<T, Clipboard>) {
          return Writer(0x13).str(m.text).done();
        } else if constexpr (std::is_same_v<T, Text>) {
          return Writer(0x14).str(m.text).done();
        } else if constexpr (std::is_same_v<T, KeyframeRequest>) {
          return Writer(0x20).done();
        } else if constexpr (std::is_same_v<T, Ping>) {
          return Writer(0x21).u64(m.clockMicros).done();
        } else if constexpr (std::is_same_v<T, Settings>) {
          return Writer(0x22).u8(m.preset).u32(m.maxBitsPerSecond).u8(m.maxFps).u16(m.maxWidth).u16(m.maxHeight)
              .done();
        } else if constexpr (std::is_same_v<T, Pause>) {
          return Writer(0x23).done();
        } else if constexpr (std::is_same_v<T, Resume>) {
          return Writer(0x24).done();
        } else if constexpr (std::is_same_v<T, RegionRequest>) {
          return Writer(0x25).u16(m.x).u16(m.y).u16(m.width).u16(m.height).done();
        } else if constexpr (std::is_same_v<T, NetworkReport>) {
          return Writer(0x26).u16(m.rttMillis).done();
        } else if constexpr (std::is_same_v<T, CaretWatch>) {
          return Writer(0x27).u8(m.on ? 1 : 0).done();
        } else if constexpr (std::is_same_v<T, UdpActivate>) {
          return Writer(0x28).u64(m.sessionId).u16(m.generation).u64(m.probeNonce).u32(m.pathToken).done();
        } else if constexpr (std::is_same_v<T, UdpDeactivate>) {
          return Writer(0x29).u64(m.sessionId).u32(m.lastDecodedFrameSeq).u8(m.reason).done();
        } else {
          static_assert(std::is_same_v<T, TcpMediaFeedback>);
          return Writer(0x2A).u32(m.lastDecodedFrameSeq).u64(m.ackedVideoBytes).u32(m.receivedKbps)
              .u32(static_cast<uint32_t>(m.owdGradientUs)).done();
        }
      },
      message);
}

Bytes Welcome(uint16_t width, uint16_t height, Codec codec) {
  return Writer(0x80).u16(kVersion).u16(width).u16(height).u8(static_cast<uint8_t>(codec)).done();
}

Bytes Pong(uint64_t clockMicros) { return Writer(0x81).u64(clockMicros).done(); }

Bytes Accepted() { return Writer(0x86).done(); }

Bytes VideoFormat(Codec codec, const std::vector<Bytes>& parameterSets) {
  Writer w(0x82);
  w.u8(static_cast<uint8_t>(codec)).u8(static_cast<uint8_t>(parameterSets.size()));
  for (const Bytes& s : parameterSets) w.u16(static_cast<uint16_t>(s.size())).bytes(s);
  return w.done();
}

Bytes VideoFrame(uint64_t captureMicros, bool keyframe, const uint8_t* sample, size_t size) {
  return Writer(0x83).u64(captureMicros).u8(keyframe ? kFrameKeyframe : 0).bytes(sample, size).done();
}

Bytes VideoFrame(uint64_t captureMicros, bool keyframe, uint32_t frameSeq, const uint8_t* sample, size_t size) {
  const uint8_t flags = static_cast<uint8_t>((keyframe ? kFrameKeyframe : 0) | kFrameHasSeq);
  return Writer(0x83).u64(captureMicros).u8(flags).u32(frameSeq).bytes(sample, size).done();
}

Bytes UdpOffer(const UdpOfferInfo& o) {
  return Writer(0x90).u16(o.udpVersion).u16(o.port).u64(o.sessionId).bytes(o.masterSecret.data(), o.masterSecret.size())
      .u16(o.maxUdpPayload).u8(o.flags).done();
}

Bytes HostUdpDeactivate(uint64_t sessionId, uint32_t lastDecodedFrameSeq, UdpReason reason) {
  return Writer(0x91).u64(sessionId).u32(lastDecodedFrameSeq).u8(static_cast<uint8_t>(reason)).done();
}

Bytes HostClipboard(const std::string& text) { return Writer(0x84).str(text).done(); }

Bytes Stats(const StatsInfo& s) {
  return Writer(0x85).u32(s.targetBitsPerSecond).u16(s.width).u16(s.height).u8(s.refineMaxQP).u32(s.frames)
      .u32(s.refines).u64(s.bytes).done();
}

Bytes Cursor(uint16_t x, uint16_t y, bool visible) { return Writer(0x87).u16(x).u16(y).u8(visible ? 1 : 0).done(); }

Bytes CursorImage(uint32_t id, uint16_t hotX, uint16_t hotY, uint16_t width, uint16_t height, const Bytes& png) {
  return Writer(0x88).u32(id).u16(hotX).u16(hotY).u16(width).u16(height).bytes(png).done();
}

Bytes CursorShape(uint32_t id) { return Writer(0x89).u32(id).done(); }

Bytes Timing(const TimingInfo& t) {
  return Writer(0x8A).u32(t.captureToEncodedMicros).u32(t.encodedToSentMicros).u16(t.rttMillis)
      .u8(t.lowLatency ? 1 : 0).u32(t.framesSent).u32(t.pictures).done();
}

Bytes Region(uint16_t x, uint16_t y, uint16_t width, uint16_t height) {
  return Writer(0x8B).u16(x).u16(y).u16(width).u16(height).done();
}

Bytes Caret(uint16_t x, uint16_t y, uint16_t width, uint16_t height, uint8_t source) {
  return Writer(0x8D).u16(x).u16(y).u16(width).u16(height).u8(source).done();
}

Bytes InputBlocked(bool blocked) { return Writer(0x8C).u8(blocked ? 1 : 0).done(); }

Bytes DesktopState(DesktopStateValue state) { return Writer(0x8E).u8(static_cast<uint8_t>(state)).done(); }

Bytes Bye(ByeReason reason, const std::string& detail) {
  return Writer(0x8F).u8(static_cast<uint8_t>(reason)).str(detail).done();
}

bool ValidUtf8(const uint8_t* s, size_t n) {
  size_t i = 0;
  while (i < n) {
    const uint8_t c = s[i];
    if (c < 0x80) {
      ++i;
      continue;
    }
    size_t len;
    uint32_t cp, min;
    if ((c & 0xE0) == 0xC0) {
      len = 2, cp = c & 0x1F, min = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3, cp = c & 0x0F, min = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4, cp = c & 0x07, min = 0x10000;
    } else {
      return false;
    }
    if (i + len > n) return false;
    for (size_t k = 1; k < len; ++k) {
      if ((s[i + k] & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (s[i + k] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    i += len;
  }
  return true;
}

}  // namespace shs::proto
