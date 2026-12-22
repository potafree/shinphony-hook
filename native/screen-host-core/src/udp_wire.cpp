// Not implemented yet.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif
#include "screen_host/udp_wire.h"

namespace shs::udp {

void EncodeOuterHeader(const OuterHeader&, uint8_t[kOuterHeaderSize]) {}
bool DecodeOuterHeader(const uint8_t*, size_t, OuterHeader*) { return false; }
size_t SealDatagram(const uint8_t[kKeySize], const uint8_t[kSaltSize], const OuterHeader&, const uint8_t*, size_t,
                    uint8_t*) {
  return 0;
}
bool OpenDatagram(const uint8_t[kKeySize], const uint8_t[kSaltSize], const uint8_t*, size_t, OuterHeader*, uint8_t*,
                  size_t*) {
  return false;
}
SecureChannel::SecureChannel(const SessionKeys&, uint64_t sessionId, Side)
    : sendKey_{}, sendSalt_{}, recvKey_{}, recvSalt_{}, sessionId_(sessionId) {}
SecureChannel::~SecureChannel() = default;
void SecureChannel::Wipe() {}
size_t SecureChannel::Seal(PacketType, const uint8_t*, size_t, uint8_t*) { return 0; }
SecureChannel::OpenResult SecureChannel::Open(const uint8_t*, size_t, OuterHeader*, uint8_t*, size_t*) {
  return OpenResult::kMalformed;
}
std::vector<uint8_t> EncodeProbeReq(const ProbeReq&) { return {}; }
std::optional<ProbeReq> DecodeProbeReq(const uint8_t*, size_t) { return std::nullopt; }
std::vector<uint8_t> EncodeProbeAck(const ProbeAck&) { return {}; }
std::optional<ProbeAck> DecodeProbeAck(const uint8_t*, size_t) { return std::nullopt; }
void EncodeShardHeader(const VideoShardHeader&, uint8_t[kShardHeaderSize]) {}
std::optional<VideoShardHeader> DecodeShardHeader(const uint8_t*, size_t) { return std::nullopt; }
void StampSendMicros(uint8_t*, uint32_t) {}
std::vector<uint8_t> EncodeInlineMeta(const InlineMeta&) { return {}; }
std::optional<InlineMeta> DecodeInlineMeta(const uint8_t*, size_t, size_t*) { return std::nullopt; }
std::vector<uint8_t> BuildFrameEnvelope(const InlineMeta*, const uint8_t*, size_t) { return {}; }
std::optional<EnvelopeView> SplitFrameEnvelope(uint8_t, const uint8_t*, size_t) { return std::nullopt; }
bool EpochNewer(uint16_t, uint16_t) { return false; }
bool EpochTracker::OfferFormat(uint16_t) { return false; }
bool EpochTracker::OfferRegion(uint16_t) { return false; }
std::vector<uint8_t> EncodeMediaFeedback(const MediaFeedback&) { return {}; }
std::optional<MediaFeedback> DecodeMediaFeedback(const uint8_t*, size_t) { return std::nullopt; }
std::vector<uint8_t> EncodeHeartbeat(const Heartbeat&) { return {}; }
std::optional<Heartbeat> DecodeHeartbeat(const uint8_t*, size_t) { return std::nullopt; }

}  // namespace shs::udp
