// Sub-frame micro-pacer: a token bucket in front of sendto(). Tokens refill at
// 1.25 x the target wire rate (1.5 x while a keyframe is at the head of the
// queue, at most max(8 Mbps, 1.5 x the rate the client acknowledges)), and
// hold at most 9600 bytes and 8 packets, so a small frame leaves at once and a
// large keyframe goes out in bursts of at most 8 packets. Retransmissions go
// to the front of the queue. The caller seals each packet when Pop hands it
// out, so the send time stamped into it is the real one. Not thread-safe.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "screen_host/udp_wire.h"

namespace shs::udp {

struct PacedPacket {
  PacketType type = PacketType::kVideoShard;
  std::vector<uint8_t> inner;  // plaintext inner payload
  bool keyframe = false;
  size_t wireSize() const { return inner.size() + kOverhead; }
};

class Pacer {
 public:
  static constexpr size_t kBurstBytes = 8 * kMaxDatagram;  // 9600
  static constexpr int kBurstPackets = 8;
  static constexpr double kFactor = 1.25;
  static constexpr double kKeyframeFactor = 1.5;
  static constexpr int64_t kKeyframeFloorBps = 8'000'000;

  explicit Pacer(int64_t targetBps = 2'000'000);
  void SetTargetBps(int64_t bps) { targetBps_ = bps > 0 ? bps : 1; }
  // The receive rate the client reports; 0 = unknown.
  void SetAckedReceiveBps(int64_t bps) { ackedBps_ = bps; }
  void Enqueue(PacedPacket p, bool front = false);
  // The next packet if the bucket allows it at nowUs.
  bool Pop(int64_t nowUs, PacedPacket* out);
  // When Pop can next succeed (nowUs if already), or -1 when the queue is empty.
  int64_t NextSendUs(int64_t nowUs);
  size_t queued() const { return queue_.size(); }
  size_t queuedBytes() const { return queuedBytes_; }
  void Clear();
  // Bytes per second the bucket refills at for the current head of queue.
  double RateBytesPerSecond() const;

 private:
  void Refill(int64_t nowUs);
  std::deque<PacedPacket> queue_;
  size_t queuedBytes_ = 0;
  int64_t targetBps_;
  int64_t ackedBps_ = 0;
  double tokens_ = static_cast<double>(kBurstBytes);
  double packetTokens_ = kBurstPackets;
  int64_t lastUs_ = INT64_MIN;
};

}  // namespace shs::udp
