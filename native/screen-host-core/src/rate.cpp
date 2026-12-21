#include "screen_host/rate.h"

#include <algorithm>

namespace shs {

namespace {
constexpr int64_t kBackOffMicros = 500'000;
constexpr int64_t kCalmMicros = 2'000'000;
constexpr int64_t kClimbMicros = 1'000'000;
}  // namespace

RateController::RateController(int64_t minBps, int64_t maxBps, int64_t startBps, int maxFps, double budgetSeconds)
    : min_(minBps),
      max_(std::max(minBps, maxBps)),
      defaultMin_(minBps),
      defaultMax_(maxBps),
      frameIntervalMicros_(1'000'000 / std::max(1, maxFps)),
      budgetSeconds_(budgetSeconds) {
  bps_ = std::min(max_, std::max(min_, startBps));
}

void RateController::Configure(int64_t maxBitsPerSecond, int maxFps) {
  const int64_t ceiling = maxBitsPerSecond > 0 ? std::max<int64_t>(250'000, maxBitsPerSecond) : defaultMax_;
  max_ = ceiling;
  min_ = std::min(defaultMin_, ceiling / 4);
  bps_ = std::min(ceiling, std::max(min_, bps_));
  frameIntervalMicros_ = 1'000'000 / std::max(1, maxFps > 0 ? maxFps : 30);
}

void RateController::SetRoundTrip(int millis) {
  budgetSeconds_ = std::min(0.25, std::max(0.05, 2.0 * millis / 1000.0));
}

int64_t RateController::budgetBytes() const {
  return static_cast<int64_t>(static_cast<double>(bps_) / 8 * budgetSeconds_ + 1e-6);
}

bool RateController::Admit(int64_t now, int64_t inFlightBytes) {
  const bool behind = inFlightBytes > budgetBytes();
  Adjust(now, behind);
  if (behind) return false;
  if (lastAdmitted_ >= 0 && now - lastAdmitted_ + 2'000 < frameIntervalMicros_) return false;
  lastAdmitted_ = now;
  return true;
}

void RateController::Adjust(int64_t now, bool behind) {
  if (behind) {
    lastBehind_ = now;
    if (now - lastChange_ >= kBackOffMicros || lastChange_ == 0) {
      bps_ = std::max(min_, static_cast<int64_t>(static_cast<double>(bps_) * 0.7));
      lastChange_ = now;
    }
    return;
  }
  if (lastBehind_ >= 0 && now - lastBehind_ < kCalmMicros) return;
  if (bps_ < max_ && now - lastChange_ >= kClimbMicros) {
    bps_ = std::min(max_, static_cast<int64_t>(static_cast<double>(bps_) * 1.15));
    lastChange_ = now;
  }
}

}  // namespace shs
