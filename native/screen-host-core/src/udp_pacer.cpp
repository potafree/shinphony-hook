#include "screen_host/udp_pacer.h"

#include <algorithm>
#include <cmath>

namespace shs::udp {

Pacer::Pacer(int64_t targetBps) : targetBps_(targetBps > 0 ? targetBps : 1) {}

double Pacer::RateBytesPerSecond() const {
  double bps = kFactor * static_cast<double>(targetBps_);
  if (!queue_.empty() && queue_.front().keyframe) {
    bps = kKeyframeFactor * static_cast<double>(targetBps_);
    if (ackedBps_ > 0) {
      const double cap = std::max(static_cast<double>(kKeyframeFloorBps), kKeyframeFactor * static_cast<double>(ackedBps_));
      bps = std::min(bps, cap);
    }
    bps = std::max(bps, kFactor * static_cast<double>(targetBps_));
  }
  return bps / 8.0;
}

void Pacer::Refill(int64_t nowUs) {
  if (lastUs_ == INT64_MIN || nowUs <= lastUs_) {
    if (lastUs_ == INT64_MIN) lastUs_ = nowUs;
    return;
  }
  const double dt = static_cast<double>(nowUs - lastUs_) / 1e6;
  lastUs_ = nowUs;
  const double rate = RateBytesPerSecond();
  tokens_ = std::min(static_cast<double>(kBurstBytes), tokens_ + rate * dt);
  // Packet credit refills as if every packet were full-size.
  packetTokens_ = std::min(static_cast<double>(kBurstPackets), packetTokens_ + rate * dt / kMaxDatagram);
}

void Pacer::Enqueue(PacedPacket p, bool front) {
  queuedBytes_ += p.wireSize();
  if (front)
    queue_.push_front(std::move(p));
  else
    queue_.push_back(std::move(p));
}

bool Pacer::Pop(int64_t nowUs, PacedPacket* out) {
  Refill(nowUs);
  if (queue_.empty()) return false;
  const double size = static_cast<double>(queue_.front().wireSize());
  if (tokens_ + 1e-9 < size || packetTokens_ + 1e-9 < 1.0) return false;
  tokens_ -= size;
  packetTokens_ -= 1.0;
  queuedBytes_ -= queue_.front().wireSize();
  *out = std::move(queue_.front());
  queue_.pop_front();
  return true;
}

int64_t Pacer::NextSendUs(int64_t nowUs) {
  Refill(nowUs);
  if (queue_.empty()) return -1;
  const double size = static_cast<double>(queue_.front().wireSize());
  const double rate = RateBytesPerSecond();
  const double needBytes = std::max(0.0, size - tokens_);
  const double needPackets = std::max(0.0, 1.0 - packetTokens_) * kMaxDatagram;
  const double wait = std::max(needBytes, needPackets) / rate;
  if (wait <= 0) return nowUs;
  return nowUs + static_cast<int64_t>(std::ceil(wait * 1e6));
}

void Pacer::Clear() {
  queue_.clear();
  queuedBytes_ = 0;
}

}  // namespace shs::udp
