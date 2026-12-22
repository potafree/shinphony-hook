// Engine C UDP media v1 datagrams. Every datagram is at most 1200 bytes:
//
//   20 B cleartext header, authenticated as AEAD associated data
//      u8  magic 0x53
//      u8  version (high nibble, 1) | packet type (low nibble)
//      u16 generation           (big-endian, as every field here)
//      u64 session id
//      u64 packet sequence      (per direction, from 1)
//   0..1164 B ChaCha20-Poly1305 ciphertext of the inner payload
//   16 B Poly1305 tag
//
// The nonce is the direction's 4-byte salt followed by the packet sequence.
// Inner payloads are fixed big-endian layouts; see the structs below.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "screen_host/udp_crypto.h"

namespace shs::udp {

constexpr uint8_t kMagic = 0x53;
constexpr uint8_t kVersion = 1;
constexpr size_t kMaxDatagram = 1200;
constexpr size_t kOuterHeaderSize = 20;
constexpr size_t kOverhead = kOuterHeaderSize + kTagSize;  // 36
constexpr size_t kMaxInner = kMaxDatagram - kOverhead;     // 1164
constexpr size_t kShardHeaderSize = 24;
constexpr size_t kShardStride = kMaxInner - kShardHeaderSize;  // 1140
constexpr size_t kProbeInnerSize = 64;
constexpr size_t kMaxNacks = 16;
// The sender stops before its packet sequence could wrap.
constexpr uint64_t kLastPacketSeq = UINT64_MAX - 1;

enum class PacketType : uint8_t {
  kProbeReq = 0x1,      // client -> host
  kProbeAck = 0x2,      // host -> client
  kVideoShard = 0x3,    // host -> client
  kFecShard = 0x4,      // host -> client
  kMediaFeedback = 0x5, // client -> host
  kHeartbeat = 0x6,     // both
};

struct OuterHeader {
  PacketType type = PacketType::kHeartbeat;
  uint16_t generation = 0;
  uint64_t sessionId = 0;
  uint64_t seq = 0;
};

void EncodeOuterHeader(const OuterHeader& h, uint8_t out[kOuterHeaderSize]);
// Magic, version, a known type and room for the tag; nothing is decrypted.
bool DecodeOuterHeader(const uint8_t* data, size_t len, OuterHeader* h);

// Seals inner (at most kMaxInner bytes) into out (room for kMaxDatagram);
// returns the datagram size, or 0 when inner is too long.
size_t SealDatagram(const uint8_t key[kKeySize], const uint8_t salt[kSaltSize], const OuterHeader& h,
                    const uint8_t* inner, size_t innerLen, uint8_t* out);
// Decodes the header and opens the payload into inner (room for kMaxInner).
// False on any malformed or unauthentic datagram; inner is untouched then.
bool OpenDatagram(const uint8_t key[kKeySize], const uint8_t salt[kSaltSize], const uint8_t* data, size_t len,
                  OuterHeader* h, uint8_t* inner, size_t* innerLen);

// One end of a session's datagram channel: seals with this side's key and
// sequence, opens with the peer's key behind the replay window.
class SecureChannel {
 public:
  enum class Side { kHost, kClient };
  enum class OpenResult { kOk, kMalformed, kWrongSession, kReplayed, kForged };

  SecureChannel(const SessionKeys& keys, uint64_t sessionId, Side side);
  ~SecureChannel();
  SecureChannel(const SecureChannel&) = delete;
  SecureChannel& operator=(const SecureChannel&) = delete;

  void SetGeneration(uint16_t g) { generation_ = g; }
  uint16_t generation() const { return generation_; }
  uint64_t sessionId() const { return sessionId_; }
  // 0 when inner is too long or the sequence is used up.
  size_t Seal(PacketType type, const uint8_t* inner, size_t innerLen, uint8_t* out);
  // The tag is checked before the replay window moves.
  OpenResult Open(const uint8_t* data, size_t len, OuterHeader* h, uint8_t* inner, size_t* innerLen);
  uint64_t nextSeq() const { return nextSeq_; }
  uint64_t highestReceived() const { return replay_.highest(); }
  // Zeroes both keys; Seal and Open fail afterwards.
  void Wipe();

 private:
  uint8_t sendKey_[kKeySize];
  uint8_t sendSalt_[kSaltSize];
  uint8_t recvKey_[kKeySize];
  uint8_t recvSalt_[kSaltSize];
  uint64_t sessionId_;
  uint16_t generation_ = 1;
  uint64_t nextSeq_ = 1;
  bool wiped_ = false;
  ReplayWindow replay_;
};

// PROBE_REQ inner, zero-padded to 64 bytes.
struct ProbeReq {
  uint64_t probeNonce = 0;
  uint64_t clientMonoUs = 0;
  uint16_t maxUdpPayload = static_cast<uint16_t>(kMaxDatagram);
};
// PROBE_ACK inner, zero-padded to 64 bytes.
struct ProbeAck {
  uint64_t probeNonce = 0;
  uint64_t clientMonoUs = 0;
  uint64_t hostMonoUs = 0;
  uint32_t pathToken = 0;
};
std::vector<uint8_t> EncodeProbeReq(const ProbeReq& p);
std::optional<ProbeReq> DecodeProbeReq(const uint8_t* data, size_t len);
std::vector<uint8_t> EncodeProbeAck(const ProbeAck& p);
std::optional<ProbeAck> DecodeProbeAck(const uint8_t* data, size_t len);

// Shard flags.
constexpr uint8_t kFlagKeyframe = 0x01;
constexpr uint8_t kFlagRefine = 0x02;
constexpr uint8_t kFlagInlineMeta = 0x04;

// The first 24 bytes of every VIDEO_SHARD and FEC_SHARD inner payload.
struct VideoShardHeader {
  uint32_t frameSeq = 0;           // shared by SSH and UDP, from 1
  uint32_t frameTotalLen = 0;      // frame envelope bytes, unpadded
  uint32_t sendMicros = 0;         // host steady clock (mod 2^32), stamped when sent
  uint16_t captureDelta100us = 0;  // send - capture, in 0.1 ms
  uint16_t formatEpoch = 0;        // VideoFormat generation, from 1
  uint16_t regionEpoch = 0;        // Region generation, from 0
  uint8_t flags = 0;
  uint8_t totalBlocks = 0;  // FEC blocks in the frame, 1..255
  uint8_t blockIdx = 0;
  uint8_t shardIdx = 0;  // data 0..k-1, parity k..k+m-1
  uint8_t blockK = 0;    // 1..32
  uint8_t blockM = 0;    // 0..12
};
void EncodeShardHeader(const VideoShardHeader& h, uint8_t out[kShardHeaderSize]);
std::optional<VideoShardHeader> DecodeShardHeader(const uint8_t* data, size_t len);
// Rewrites sendMicros inside an encoded shard (bytes 8..11).
void StampSendMicros(uint8_t* shard, uint32_t micros);

// Region and VideoFormat, carried at the front of a keyframe's envelope
// (flag HAS_INLINE_META) so a keyframe that overtakes the SSH copies of
// Region (0x8B) and VideoFormat (0x82) still decodes with the right ones:
//   u16 region x, y, w, h; u8 codec; u8 ps_count; ps_count x (u16 len, bytes)
struct InlineMeta {
  uint16_t regionX = 0, regionY = 0, regionW = 0, regionH = 0;
  uint8_t codec = 0;  // shs::Codec
  std::vector<std::vector<uint8_t>> parameterSets;
  bool operator==(const InlineMeta&) const = default;
};
std::vector<uint8_t> EncodeInlineMeta(const InlineMeta& m);
// Reads one InlineMeta from the front of data; *consumed gets its size.
std::optional<InlineMeta> DecodeInlineMeta(const uint8_t* data, size_t len, size_t* consumed);

// The bytes a frame's shards carry: the inline metadata (when given) and the
// length-prefixed access unit.
std::vector<uint8_t> BuildFrameEnvelope(const InlineMeta* meta, const uint8_t* sample, size_t sampleLen);
struct EnvelopeView {
  std::optional<InlineMeta> meta;
  const uint8_t* sample = nullptr;
  size_t sampleLen = 0;
};
std::optional<EnvelopeView> SplitFrameEnvelope(uint8_t flags, const uint8_t* envelope, size_t len);

// True when epoch a is newer than b in 16-bit serial arithmetic (RFC 1982).
bool EpochNewer(uint16_t a, uint16_t b);

// The client's current Region/VideoFormat generations. Offer returns true
// once per new epoch, whichever channel brings it first; later copies of the
// same or older epochs return false, so applying metadata is idempotent.
class EpochTracker {
 public:
  bool OfferFormat(uint16_t epoch);
  bool OfferRegion(uint16_t epoch);
  uint16_t format() const { return format_; }
  uint16_t region() const { return region_; }

 private:
  uint16_t format_ = 0, region_ = 0;
  bool haveFormat_ = false, haveRegion_ = false;
};

struct NackEntry {
  uint32_t frameSeq = 0;
  uint8_t blockIdx = 0;
  uint8_t shardIdx = 0;
  bool operator==(const NackEntry&) const = default;
};

constexpr uint8_t kFeedbackKeyframeRequest = 0x01;

// MEDIA_FEEDBACK inner:
//   u32 last_decoded_frame_seq, u32 last_complete_frame_seq, u32 received_kbps,
//   i32 owd_us, u16 loss_q16, u16 ssh_rtt_ms, u32 ack_seq, u8 flags,
//   u8 nack_count (0..16), nack_count x (u32 frame_seq, u8 block, u8 shard)
// owd_us is the raw one-way sample of the newest frame: client arrival time
// minus the frame's last sendMicros, mod 2^32. It includes the clock offset;
// the host's rate controller removes it with a windowed minimum. loss_q16 is
// the share of packets lost since the previous feedback, 65535 = 100%.
// ack_seq is the low 32 bits of the highest packet sequence received, so the
// host knows how much it has in flight without counting lost packets.
// flags bit 0 asks for a keyframe (also sent over SSH).
struct MediaFeedback {
  uint32_t lastDecodedFrameSeq = 0;
  uint32_t lastCompleteFrameSeq = 0;
  uint32_t receivedKbps = 0;
  int32_t owdUs = 0;
  uint16_t lossQ16 = 0;
  uint16_t sshRttMs = 0;
  uint32_t ackSeq = 0;
  uint8_t flags = 0;
  std::vector<NackEntry> nacks;
};
std::vector<uint8_t> EncodeMediaFeedback(const MediaFeedback& f);
std::optional<MediaFeedback> DecodeMediaFeedback(const uint8_t* data, size_t len);

struct Heartbeat {
  uint64_t senderMonoUs = 0;
  uint64_t echoedPeerMonoUs = 0;
};
std::vector<uint8_t> EncodeHeartbeat(const Heartbeat& h);
std::optional<Heartbeat> DecodeHeartbeat(const uint8_t* data, size_t len);

}  // namespace shs::udp
