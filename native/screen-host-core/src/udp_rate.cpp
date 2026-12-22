#include "screen_host/udp_rate.h"

#include <algorithm>

namespace shs::udp {

namespace {
constexpr int64_t kMinWindowUs = 10'000'000;
constexpr double kDriftUsPerUs = 0.05e-3;  // 0.05 ms per second
constexpr double kAlpha = 0.2;
constexpr int64_t kTrendUs = 200'000;
constexpr double kLossAlpha = 0.1;
constexpr int64_t kDecreaseGapUs = 150'000;
constexpr int64_t kClimbAfterUs = 1'000'000;
constexpr int64_t kClampSilenceUs = 300'000;
constexpr int64_t kFallbackSilenceUs = 600'000;
constexpr size_t kSentLogMax = 8192;
}  // namespace

UdpRateController::UdpRateController(UdpRateConfig cfg) : cfg_(cfg) {
  cfg_.maxBps = std::max(cfg_.minBps, cfg_.maxBps);
  wireBps_ = std::clamp(cfg_.startBps, cfg_.minBps, cfg_.maxBps);
}

int64_t UdpRateController::encoderTargetBps() const {
  return static_cast<int64_t>(static_cast<double>(wireBps_) / (1.0 + FecOverhead(lossEwma_)));
}

int64_t UdpRateController::inFlightBytes() const {
  if (!haveAcked_) return 0;
  return static_cast<int64_t>(sentBytes_ - ackedBytes_);
}

void UdpRateController::OnSent(int64_t nowUs, uint64_t packetSeq, uint32_t wireBytes) {
  if (startUs_ < 0) startUs_ = nowUs;
  sentBytes_ += wireBytes;
  sentLog_.emplace_back(static_cast<uint32_t>(packetSeq), sentBytes_);
  while (sentLog_.size() > kSentLogMax) sentLog_.pop_front();
}

void UdpRateController::UpdateDelay(int64_t nowUs, int32_t owdUs) {
  if (!haveOwd_) {
    owdUnwrapped_ = owdUs;
    haveOwd_ = true;
  } else {
    owdUnwrapped_ += static_cast<int32_t>(static_cast<uint32_t>(owdUs) - static_cast<uint32_t>(lastRawOwd_));
  }
  lastRawOwd_ = owdUs;
  const int64_t d = owdUnwrapped_;
  while (!minWindow_.empty() && minWindow_.back().second >= d) minWindow_.pop_back();
  minWindow_.emplace_back(nowUs, d);
  while (minWindow_.front().first < nowUs - kMinWindowUs) minWindow_.pop_front();
  const double windowMin = static_cast<double>(minWindow_.front().second);
  if (!haveDmin_) {
    dMin_ = windowMin;
    haveDmin_ = true;
  } else {
    dMin_ = std::min(dMin_ + kDriftUsPerUs * static_cast<double>(nowUs - dMinTimeUs_), windowMin);
  }
  dMinTimeUs_ = nowUs;
  const double q = std::max(0.0, static_cast<double>(d) - dMin_);
  qHatUs_ = kAlpha * q + (1 - kAlpha) * qHatUs_;
  qHistory_.emplace_back(nowUs, qHatUs_);
  while (qHistory_.size() > 2 && qHistory_[1].first <= nowUs - kTrendUs) qHistory_.pop_front();
  gradientUs_ = qHatUs_ - qHistory_.front().second;
}

void UdpRateController::OnFeedback(int64_t nowUs, const RateFeedback& f) {
  lastFeedbackUs_ = nowUs;
  if (startUs_ < 0) startUs_ = nowUs;
  if (f.hasOwd) UpdateDelay(nowUs, f.owdUs);
  lossEwma_ = kLossAlpha * std::clamp(f.loss, 0.0, 1.0) + (1 - kLossAlpha) * lossEwma_;
  if (f.sshRttMs > 0) {
    lastSshRttMs_ = f.sshRttMs;
    minSshRttMs_ = minSshRttMs_ ? std::min(minSshRttMs_, f.sshRttMs) : f.sshRttMs;
  }
  if (f.hasAckSeq) {
    // The newest send at or before the acknowledged sequence.
    for (auto it = sentLog_.rbegin(); it != sentLog_.rend(); ++it) {
      if (static_cast<int32_t>(f.ackSeq - it->first) >= 0) {
        if (!haveAcked_ || it->second > ackedBytes_) ackedBytes_ = it->second;
        haveAcked_ = true;
        break;
      }
    }
  }

  const double qMs = qHatUs_ / 1000.0;
  const double gMs = gradientUs_ / 1000.0;
  const double rttS = std::max(0.05, lastSshRttMs_ / 1000.0);
  const double budget = 1.5 * static_cast<double>(wireBps_) / 8.0 * rttS;
  const bool sshInflated = minSshRttMs_ > 0 && lastSshRttMs_ > 1.35 * minSshRttMs_ + 15;
  const bool overuse = (qMs > 25 && gMs > 5) || qMs > 45 || sshInflated ||
                       static_cast<double>(inFlightBytes()) > budget;
  if (overuse) {
    mode_ = Mode::kOveruse;
    underuseSinceUs_ = -1;
    if (nowUs - lastDecreaseUs_ >= kDecreaseGapUs) {
      const int64_t received = f.receivedBps > 0 ? f.receivedBps : wireBps_;
      wireBps_ = std::max(cfg_.minBps, static_cast<int64_t>(0.8 * static_cast<double>(std::min(wireBps_, received))));
      lastDecreaseUs_ = nowUs;
      ++decreases_;
    }
    return;
  }
  if (qMs < 10 && gMs <= 2 && lossEwma_ < 0.01) {
    mode_ = Mode::kUnderuse;
    if (underuseSinceUs_ < 0) {
      underuseSinceUs_ = nowUs;
    } else if (nowUs - underuseSinceUs_ >= kClimbAfterUs) {
      wireBps_ = std::min(cfg_.maxBps, static_cast<int64_t>(static_cast<double>(wireBps_) * 1.08) + 100'000);
      underuseSinceUs_ = nowUs;
    }
    return;
  }
  // q_hat 10..25 ms, loss above 1%, or a rising trend: hold.
  mode_ = Mode::kHold;
  underuseSinceUs_ = -1;
}

void UdpRateController::RestartWatchdog() {
  startUs_ = -1;
  lastFeedbackUs_ = -1;
  fallback_ = false;
}

void UdpRateController::Tick(int64_t nowUs) {
  if (startUs_ < 0) {
    startUs_ = nowUs;
    return;
  }
  const int64_t since = lastFeedbackUs_ >= 0 ? lastFeedbackUs_ : startUs_;
  const int64_t silent = nowUs - since;
  if (silent >= kClampSilenceUs) wireBps_ = cfg_.minBps;
  if (silent >= kFallbackSilenceUs) fallback_ = true;
}

void LossMeter::OnPacket(uint64_t seq) {
  if (!any_) {
    any_ = true;
    intervalStart_ = seq - 1;
    highest_ = seq;
  }
  if (seq > highest_) highest_ = seq;
  ++received_;
}

double LossMeter::Take() {
  if (!any_) return 0;
  const uint64_t expected = highest_ - intervalStart_;
  double loss = 0;
  if (expected > 0 && received_ < expected) loss = 1.0 - static_cast<double>(received_) / static_cast<double>(expected);
  intervalStart_ = highest_;
  received_ = 0;
  return loss;
}

}  // namespace shs::udp
