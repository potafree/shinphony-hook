// Not implemented yet.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif
#include "screen_host/udp_rate.h"

namespace shs::udp {

UdpRateController::UdpRateController(UdpRateConfig cfg) : cfg_(cfg), wireBps_(0) {}
int64_t UdpRateController::encoderTargetBps() const { return 0; }
int64_t UdpRateController::inFlightBytes() const { return 0; }
void UdpRateController::OnSent(int64_t, uint64_t, uint32_t) {}
void UdpRateController::UpdateDelay(int64_t, int32_t) {}
void UdpRateController::OnFeedback(int64_t, const RateFeedback&) {}
void UdpRateController::Tick(int64_t) {}
void LossMeter::OnPacket(uint64_t) {}
double LossMeter::Take() { return 0; }

}  // namespace shs::udp
