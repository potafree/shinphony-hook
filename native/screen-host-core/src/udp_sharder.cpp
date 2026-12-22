// Not implemented yet.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif
#include "screen_host/udp_sharder.h"

namespace shs::udp {

int FecTier(double) { return 0; }
FecParams ScheduleFec(double, bool) { return FecParams{}; }
double FecOverhead(double) { return 0; }
std::vector<int> PlanBlocks(int, int) { return {}; }
std::vector<ShardPacket> Packetize(const FrameInfo&, const uint8_t*, size_t, FecParams) { return {}; }
void RetransmitRing::Store(const ShardPacket&) {}
const ShardPacket* RetransmitRing::Find(uint32_t, uint8_t, uint8_t) const { return nullptr; }
bool Reassembler::OnShard(const uint8_t*, size_t, int64_t) { return false; }
bool Reassembler::Finish(uint32_t, Frame&, int64_t) { return false; }
std::vector<CompletedFrame> Reassembler::TakeCompleted() { return {}; }
std::vector<NackEntry> Reassembler::CollectNacks(int64_t, int, size_t) { return {}; }
bool Reassembler::StillMissing(const NackEntry&) const { return false; }
std::vector<uint32_t> Reassembler::Expire(int64_t, int64_t) { return {}; }
void SequenceGate::Push(CompletedFrame, int64_t) {}
void SequenceGate::MarkLost(uint32_t) {}
std::vector<CompletedFrame> SequenceGate::Drain(int64_t, const std::function<bool(uint32_t)>&) { return {}; }
bool SequenceGate::KeyframeRequestDue(int64_t, int) { return false; }

}  // namespace shs::udp
