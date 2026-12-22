// Not implemented yet.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif
#include "screen_host/udp_pacer.h"

namespace shs::udp {

Pacer::Pacer(int64_t targetBps) : targetBps_(targetBps) {}
double Pacer::RateBytesPerSecond() const { return 0; }
void Pacer::Refill(int64_t) {}
void Pacer::Enqueue(PacedPacket, bool) {}
bool Pacer::Pop(int64_t, PacedPacket*) { return false; }
int64_t Pacer::NextSendUs(int64_t) { return -1; }
void Pacer::Clear() {}

}  // namespace shs::udp
