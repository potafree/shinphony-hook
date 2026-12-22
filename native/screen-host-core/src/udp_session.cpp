// Not implemented yet.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif
#include "screen_host/udp_session.h"

namespace shs::udp {

HostSession::HostSession(const uint8_t*, uint64_t sessionId, UdpRateConfig rate)
    : channel_(std::make_unique<SecureChannel>(keys_, sessionId, SecureChannel::Side::kHost)), rate_(rate) {}
HostSession::~HostSession() = default;
void HostSession::Close() {}
HostSession::Event HostSession::Receive(const uint8_t*, size_t, const Endpoint&, int64_t, std::vector<uint8_t>*) {
  return Event::kDropped;
}
void HostSession::OnFeedback(const MediaFeedback&, int64_t) {}
bool HostSession::Activate(uint64_t, uint32_t) { return false; }
bool HostSession::SubmitFrame(const FrameInfo&, const uint8_t*, size_t, int64_t) { return false; }
size_t HostSession::Poll(int64_t, uint8_t*) { return 0; }
int64_t HostSession::NextSendUs(int64_t) { return -1; }
size_t HostSession::MakeHeartbeat(int64_t, uint8_t*) { return 0; }
void HostSession::Tick(int64_t) {}
bool HostSession::TakeKeyframeRequest(int64_t) { return false; }

ClientSession::ClientSession(const uint8_t*, uint64_t sessionId)
    : channel_(std::make_unique<SecureChannel>(keys_, sessionId, SecureChannel::Side::kClient)) {}
ClientSession::~ClientSession() = default;
int64_t ClientSession::ExpireUs() const { return 0; }
void ClientSession::SetRttMs(int) {}
size_t ClientSession::MakeProbe(uint64_t, int64_t, uint8_t*) { return 0; }
ClientSession::Event ClientSession::Receive(const uint8_t*, size_t, int64_t) { return Event::kDropped; }
void ClientSession::Collect(int64_t) {}
std::vector<CompletedFrame> ClientSession::TakeDecodable(int64_t) { return {}; }
bool ClientSession::HasUrgentFeedback(int64_t) { return false; }
size_t ClientSession::MakeFeedback(int64_t, int, uint8_t*) { return 0; }

}  // namespace shs::udp
