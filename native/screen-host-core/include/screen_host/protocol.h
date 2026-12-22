// Engine C wire protocol v1 (docs/screen-protocol.md): framing, client ->
// host decoding, host -> client encoding.
#pragma once

#include <array>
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

// UDP media v1 control on the SSH stream (docs/screen-protocol.md › UDP
// media). Hosts that do not know them skip them by length.
enum class UdpReason : uint8_t { kTimeout = 1, kLossThreshold = 2, kPathChange = 3, kUserSshOnly = 4 };
// 0x28: the client echoes a PROBE_ACK; video from the next frame on goes
// over UDP to the address that probe came from.
struct UdpActivate {
  uint64_t sessionId = 0;
  uint16_t generation = 0;
  uint64_t probeNonce = 0;
  uint32_t pathToken = 0;
  bool operator==(const UdpActivate&) const = default;
};
// 0x29 (client -> host; 0x91 is the host's): video goes back to SSH.
struct UdpDeactivate {
  uint64_t sessionId = 0;
  uint32_t lastDecodedFrameSeq = 0;
  uint8_t reason = 0;  // UdpReason
  bool operator==(const UdpDeactivate&) const = default;
};
// 0x2A: what the client decoded and received while video comes over SSH (or
// UDP upstream is lost), every 250 ms.
struct TcpMediaFeedback {
  uint32_t lastDecodedFrameSeq = 0;
  uint64_t ackedVideoBytes = 0;  // VideoFrame sample bytes received over SSH
  uint32_t receivedKbps = 0;
  int32_t owdGradientUs = 0;
  bool operator==(const TcpMediaFeedback&) const = default;
};

using ClientMessage = std::variant<Hello, Pointer, Scroll, Key, Clipboard, Text, KeyframeRequest, Ping, Settings,
                                   Pause, Resume, NetworkReport, RegionRequest, CaretWatch, UdpActivate,
                                   UdpDeactivate, TcpMediaFeedback>;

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
// VideoFrame flags.
constexpr uint8_t kFrameKeyframe = 0x01;
constexpr uint8_t kFrameHasSeq = 0x02;  // u32 frame_seq follows the flags
Bytes VideoFrame(uint64_t captureMicros, bool keyframe, const uint8_t* sample, size_t size);
// With HAS_FRAME_SEQ: the sequence number TCP and UDP frames share (from 1).
Bytes VideoFrame(uint64_t captureMicros, bool keyframe, uint32_t frameSeq, const uint8_t* sample, size_t size);
// 0x90 UdpOffer: u16 udp_version, u16 udp_port, u64 session_id,
// u8[32] udp_master_secret, u16 max_udp_payload, u8 flags.
constexpr uint16_t kUdpVersion = 1;
constexpr uint8_t kUdpOfferFrameSeq = 0x01;  // VideoFrame may carry HAS_FRAME_SEQ
struct UdpOfferInfo {
  uint16_t udpVersion = kUdpVersion;
  uint16_t port = 0;
  uint64_t sessionId = 0;
  std::array<uint8_t, 32> masterSecret{};
  uint16_t maxUdpPayload = 1200;
  uint8_t flags = kUdpOfferFrameSeq;
};
Bytes UdpOffer(const UdpOfferInfo& offer);
// 0x91 UdpDeactivate (host -> client): u64 session_id,
// u32 last_decoded_frame_seq, u8 reason.
Bytes HostUdpDeactivate(uint64_t sessionId, uint32_t lastDecodedFrameSeq, UdpReason reason);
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
