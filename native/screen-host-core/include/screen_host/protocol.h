// Engine C wire protocol v1 (docs/screen-protocol.md): framing, client ->
// host decoding, host -> client encoding.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "screen_host/nal.h"

namespace shs::proto {

using Bytes = std::vector<uint8_t>;

constexpr uint16_t kVersion = 1;
constexpr size_t kMaxPayload = size_t{16} << 20;
constexpr size_t kMaxPreAuthPayload = size_t{4} << 10;

enum class ByeReason : uint8_t { kAuth = 1, kBusy = 2, kHostStopped = 3, kProtocolError = 4, kPermissionMissing = 5 };

// Client -> host.
struct Hello {
  uint16_t version = 0;
  std::string token;
  uint16_t maxWidth = 0, maxHeight = 0;
  bool operator==(const Hello&) const = default;
};
struct Pointer {
  uint16_t x = 0, y = 0;
  uint8_t buttons = 0;  // bit 0 left, 1 middle, 2 right
  bool operator==(const Pointer&) const = default;
};
struct Scroll {
  uint16_t x = 0, y = 0;
  int16_t dx = 0, dy = 0;
  bool operator==(const Scroll&) const = default;
};
struct Key {
  uint32_t keysym = 0;
  bool down = false;
  bool operator==(const Key&) const = default;
};
struct Clipboard {
  std::string text;
  bool operator==(const Clipboard&) const = default;
};
struct Text {
  std::string text;
  bool operator==(const Text&) const = default;
};
struct KeyframeRequest {
  bool operator==(const KeyframeRequest&) const = default;
};
struct Ping {
  uint64_t clockMicros = 0;
  bool operator==(const Ping&) const = default;
};
struct Settings {
  uint8_t preset = 0;  // 0 Auto, 1 Best, 2 Data saver
  uint32_t maxBitsPerSecond = 0;
  uint8_t maxFps = 0;
  uint16_t maxWidth = 0, maxHeight = 0;
  bool operator==(const Settings&) const = default;
};
struct Pause {
  bool operator==(const Pause&) const = default;
};
struct Resume {
  bool operator==(const Resume&) const = default;
};
struct NetworkReport {
  uint16_t rttMillis = 0;
  bool operator==(const NetworkReport&) const = default;
};
struct RegionRequest {
  uint16_t x = 0, y = 0, width = 0, height = 0;
  bool operator==(const RegionRequest&) const = default;
};
struct CaretWatch {
  bool on = false;
  bool operator==(const CaretWatch&) const = default;
};

using ClientMessage = std::variant<Hello, Pointer, Scroll, Key, Clipboard, Text, KeyframeRequest, Ping, Settings,
                                   Pause, Resume, NetworkReport, RegionRequest, CaretWatch>;

enum class ReadStatus { kOk, kTooLarge, kMalformed };

// Incremental decoder of client messages. Unknown types are skipped by length.
// After an error the reader is spent: the connection must be closed.
class Reader {
 public:
  void set_max_payload(size_t limit) { maxPayload_ = limit; }
  ReadStatus Feed(const uint8_t* data, size_t size, std::vector<ClientMessage>* out);

 private:
  Bytes buffer_;
  size_t maxPayload_ = kMaxPayload;
};

// Encodes a client message (tests and tools).
Bytes EncodeClient(const ClientMessage& message);

// Host -> client; each returns the whole framed message.
struct StatsInfo {
  uint32_t targetBitsPerSecond = 0;
  uint16_t width = 0, height = 0;
  uint8_t refineMaxQP = 0;
  uint32_t frames = 0, refines = 0;
  uint64_t bytes = 0;
  bool operator==(const StatsInfo&) const = default;
};
struct TimingInfo {
  uint32_t captureToEncodedMicros = 0, encodedToSentMicros = 0;
  uint16_t rttMillis = 0;
  bool lowLatency = false;
  uint32_t framesSent = 0, pictures = 0;
};

Bytes Welcome(uint16_t width, uint16_t height, Codec codec);
Bytes Pong(uint64_t clockMicros);
Bytes Accepted();
Bytes VideoFormat(Codec codec, const std::vector<Bytes>& parameterSets);
Bytes VideoFrame(uint64_t captureMicros, bool keyframe, const uint8_t* sample, size_t size);
Bytes HostClipboard(const std::string& text);
Bytes Stats(const StatsInfo& stats);
Bytes Cursor(uint16_t x, uint16_t y, bool visible);
Bytes CursorImage(uint32_t id, uint16_t hotX, uint16_t hotY, uint16_t width, uint16_t height, const Bytes& png);
Bytes CursorShape(uint32_t id);
Bytes Timing(const TimingInfo& timing);
Bytes Region(uint16_t x, uint16_t y, uint16_t width, uint16_t height);
Bytes Caret(uint16_t x, uint16_t y, uint16_t width, uint16_t height, uint8_t source);
// 0x8E: the host's desktop is shown (active), the lock or sign-in screen
// (locked), or another secure desktop such as a UAC prompt (secure).
enum class DesktopStateValue : uint8_t { kActive = 0, kLocked = 1, kSecure = 2 };
Bytes DesktopState(DesktopStateValue state);
// 0x8C: input reaches the desktop (false), or the host's injected input is
// blocked (true): a window running at a higher integrity level, such as an
// administrator's, has the focus.
Bytes InputBlocked(bool blocked);
Bytes Bye(ByeReason reason, const std::string& detail);

// Well-formed UTF-8: no overlong forms, surrogates or code points above U+10FFFF.
bool ValidUtf8(const uint8_t* data, size_t size);

}  // namespace shs::proto
