// Delay-gradient congestion control for UDP video. sendto() never pushes
// back, so the rate comes from the client's MEDIA_FEEDBACK (about 20 Hz):
//
//  - d: raw one-way delay samples (arrival - send, clock offset included).
//    d_min is their 10 s windowed minimum, allowed to creep up 0.05 ms/s to
//    follow clock drift. q = d - d_min, smoothed by an EWMA (alpha 0.2) into
//    q_hat; the trend g is q_hat now minus q_hat 200 ms ago.
//  - Overuse, at most once per 150 ms: q_hat > 25 ms and g > 5 ms, or
//    q_hat > 45 ms, or SSH RTT > 1.35 x its minimum + 15 ms, or more bytes in
//    flight than 1.5 x rate x max(50 ms, RTT). The wire rate drops to
//    max(min, 0.8 x min(rate, received rate)).
//  - Hold: q_hat 10..25 ms or loss above 2%.
//  - Underuse: q_hat < 10 ms, g <= 2 ms and loss below 1% for 1 s: the rate
//    climbs to min(max, rate x 1.08 + 100 kbps), once per second.
//  - The encoder gets the wire rate less the FEC parity share; the 8x refine
//    boost is off while the loss EWMA is 1% or more.
//  - Watchdog: no feedback for 300 ms clamps the rate to the minimum; 600 ms
//    asks for fallback to SSH.
// Times are in microseconds of the host's steady clock. Not thread-safe.
#pragma once

#include <cstdint>
#include <deque>

#include "screen_host/udp_sharder.h"

namespace shs::udp {

struct UdpRateConfig {
  int64_t minBps = 500'000;
  int64_t maxBps = 12'000'000;
  int64_t startBps = 2'000'000;
};

struct RateFeedback {
  int32_t owdUs = 0;          // raw one-way delay sample (mod 2^32)
  bool hasOwd = true;
  int64_t receivedBps = 0;    // client's receive rate; 0 = unknown
  double loss = 0;            // packet loss since the previous feedback, 0..1
  int sshRttMs = 0;           // latest SSH Ping/Pong round trip; 0 = unknown
  uint32_t ackSeq = 0;        // low 32 bits of the highest packet seq received
  bool hasAckSeq = true;
};

class UdpRateController {
 public:
  enum class Mode { kHold, kOveruse, kUnderuse };

  explicit UdpRateController(UdpRateConfig cfg = {});
  // Every datagram the pacer handed to sendto(): its packet sequence and size.
  void OnSent(int64_t nowUs, uint64_t packetSeq, uint32_t wireBytes);
  void OnFeedback(int64_t nowUs, const RateFeedback& f);
  // The watchdog; call at least every 50 ms.
  void Tick(int64_t nowUs);
  // The path was given up (or is new again): the watchdog counts from the
  // next Tick and no fallback is pending. The rate is kept.
  void RestartWatchdog();

  int64_t totalWireBps() const { return wireBps_; }
  int64_t encoderTargetBps() const;
  double lossEwma() const { return lossEwma_; }
  double queueDelayMs() const { return qHatUs_ / 1000.0; }
  double gradientMs() const { return gradientUs_ / 1000.0; }
  bool refineBoostAllowed() const { return lossEwma_ < 0.01; }
  bool fallbackRequested() const { return fallback_; }
  Mode mode() const { return mode_; }
  FecParams Fec(bool keyframe) const { return ScheduleFec(lossEwma_, keyframe); }
  int64_t inFlightBytes() const;
  uint64_t decreases() const { return decreases_; }

 private:
  void UpdateDelay(int64_t nowUs, int32_t owdUs);

  UdpRateConfig cfg_;
  int64_t wireBps_;
  // Delay estimator.
  bool haveOwd_ = false;
  int32_t lastRawOwd_ = 0;
  int64_t owdUnwrapped_ = 0;
  std::deque<std::pair<int64_t, int64_t>> minWindow_;  // (time, d), increasing d
  bool haveDmin_ = false;
  double dMin_ = 0;
  int64_t dMinTimeUs_ = 0;
  double qHatUs_ = 0;
  double gradientUs_ = 0;
  std::deque<std::pair<int64_t, double>> qHistory_;
  // Loss and SSH.
  double lossEwma_ = 0;
  int minSshRttMs_ = 0;
  int lastSshRttMs_ = 0;
  // In flight.
  uint64_t sentBytes_ = 0;  // cumulative
  std::deque<std::pair<uint32_t, uint64_t>> sentLog_;  // (seq low 32 bits, sentBytes_ after it)
  uint64_t ackedBytes_ = 0;  // sentBytes_ as of the client's ack_seq
  bool haveAcked_ = false;
  // Control.
  Mode mode_ = Mode::kHold;
  int64_t lastDecreaseUs_ = INT64_MIN / 2;
  int64_t underuseSinceUs_ = -1;
  int64_t lastFeedbackUs_ = -1;
  int64_t startUs_ = -1;
  bool fallback_ = false;
  uint64_t decreases_ = 0;
};

// The client's side of the loss number: packets received against the span of
// packet sequences seen since the previous report.
class LossMeter {
 public:
  void OnPacket(uint64_t seq);
  // Loss since the previous call, 0..1, and starts a new interval.
  double Take();

 private:
  uint64_t highest_ = 0;
  uint64_t intervalStart_ = 0;  // highest seq at the previous Take
  uint64_t received_ = 0;
  bool any_ = false;
};

}  // namespace shs::udp
