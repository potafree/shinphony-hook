// Frames to shards and back.
//
// Sender: a frame envelope is cut into 1140-byte data shards (the last one
// shorter), grouped into FEC blocks of at most k data shards, and each block
// gets m Cauchy RS parity shards (udp_fec.h). k and m follow the loss tier.
// The last data shards are kept in a 256-slot ring for selective NACKs.
//
// Receiver: shards are collected per block; a block is rebuilt as soon as k
// of its shards arrived, a frame is complete when all of its blocks are. The
// NACK selector asks for just enough missing data shards to reach k (again,
// once, if the first request goes unanswered for 1.5 x RTT + 20 ms), and
// only when the round trip is at most 120 ms. The sequence gate releases a
// non-keyframe only when it directly follows the last decoded frame.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "screen_host/udp_wire.h"

namespace shs::udp {

struct FecParams {
  int maxK = 16;  // data shards per block, at most
  int m = 1;      // parity shards per block
};

// Loss tiers (loss as a fraction, 0.01 = 1%):
//   tier 0  loss < 0.3%           P: k <= 16, m = 1   keyframe: k <= 16, m = 2
//   tier 1  0.3% <= loss <= 2.5%  P: k <= 15, m = 3   keyframe: k <= 12, m = 4
//   tier 2  loss > 2.5%           P: k <= 10, m = 4   keyframe: k <= 8,  m = 4
int FecTier(double loss);
FecParams ScheduleFec(double loss, bool keyframe);
// Parity bytes per data byte for a P-frame at this loss (m / maxK).
double FecOverhead(double loss);

// Data shards per block for a frame of dataShards shards, as even as
// possible: ceil(dataShards / maxK) blocks, the first ones one shard larger.
// Raises maxK (up to 32) when the frame would need more than 255 blocks;
// empty when it still does or dataShards is 0.
std::vector<int> PlanBlocks(int dataShards, int maxK);

struct FrameInfo {
  uint32_t frameSeq = 0;
  uint16_t captureDelta100us = 0;
  uint16_t formatEpoch = 0;
  uint16_t regionEpoch = 0;
  uint8_t flags = 0;  // kFlagKeyframe | kFlagRefine | kFlagInlineMeta
};

// One inner payload ready for the pacer: the shard header (sendMicros 0 until
// stamped) followed by the shard bytes.
struct ShardPacket {
  PacketType type = PacketType::kVideoShard;
  VideoShardHeader header;
  std::vector<uint8_t> inner;
};

// All shards of a frame, block by block: k data shards then m parity shards.
// Empty when the envelope is empty or too large (> 255 blocks of 32).
std::vector<ShardPacket> Packetize(const FrameInfo& frame, const uint8_t* envelope, size_t len, FecParams fec);

// The data shards sent most recently, for NACK retransmission.
class RetransmitRing {
 public:
  static constexpr size_t kSlots = 256;
  void Store(const ShardPacket& p);
  const ShardPacket* Find(uint32_t frameSeq, uint8_t blockIdx, uint8_t shardIdx) const;

 private:
  struct Slot {
    bool used = false;
    ShardPacket packet;
  };
  std::array<Slot, kSlots> slots_{};
  size_t next_ = 0;
};

struct CompletedFrame {
  uint32_t frameSeq = 0;
  uint8_t flags = 0;
  uint16_t formatEpoch = 0;
  uint16_t regionEpoch = 0;
  std::vector<uint8_t> envelope;
  uint32_t lastSendMicros = 0;   // sendMicros of the newest shard received
  int64_t lastArrivalUs = 0;     // when that shard arrived
  int64_t completedUs = 0;
  bool usedParity = false;       // a data shard was rebuilt by FEC
};

class Reassembler {
 public:
  // Shards of frames more than this many frames behind the newest are dropped.
  explicit Reassembler(uint32_t maxSpan = 256) : maxSpan_(maxSpan) {}
  // Feeds one VIDEO_SHARD or FEC_SHARD inner payload. False when it is
  // malformed or inconsistent with the frame's earlier shards.
  bool OnShard(const uint8_t* inner, size_t len, int64_t nowUs);
  std::vector<CompletedFrame> TakeCompleted();
  // Missing data shards to request: for each block that can no longer reach
  // k shards on its own (a later block or frame arrived, or nothing came for
  // 12 ms), just enough missing data shards to reach k. A shard is asked for
  // again only when the first request went unanswered for 1.5 x RTT + 20 ms,
  // and at most twice; that retry round asks for one spare shard. None when
  // rttMs > 120.
  std::vector<NackEntry> CollectNacks(int64_t nowUs, int rttMs, size_t max = kMaxNacks);
  // Drops incomplete frames that received nothing for deadlineUs (shards,
  // parity or retransmissions) and returns their sequence numbers.
  std::vector<uint32_t> Expire(int64_t nowUs, int64_t deadlineUs);
  // True while the frame is incomplete and this data shard has not arrived.
  bool StillMissing(const NackEntry& e) const;
  // True while some but not all of a frame's shards have arrived.
  bool InProgress(uint32_t frameSeq) const { return frames_.count(frameSeq) != 0; }
  uint32_t newestFrame() const { return newest_; }
  uint64_t fecRecoveredBlocks() const { return fecRecovered_; }

 private:
  struct Block {
    int k = 0, m = 0;
    size_t shardLen = 0;
    std::vector<std::vector<uint8_t>> shards;  // k + m, empty = missing
    std::vector<uint8_t> nackCount;     // per data shard
    std::vector<int64_t> lastNackUs;
    int rounds = 0;           // NACK rounds sent for this block
    bool extraAsked = false;  // the retry asked for one spare shard
    int received = 0;
    bool done = false;
    int64_t lastArrivalUs = 0;
  };
  struct Frame {
    VideoShardHeader first;
    std::vector<Block> blocks;
    int blocksDone = 0;
    int64_t firstArrivalUs = 0;
    int64_t lastArrivalUs = 0;
    uint32_t lastSendMicros = 0;
    bool usedParity = false;
  };
  bool Finish(uint32_t seq, Frame& f, int64_t nowUs);

  std::map<uint32_t, Frame> frames_;
  std::map<uint32_t, bool> finished_;  // recently completed or expired
  std::vector<CompletedFrame> completed_;
  uint32_t maxSpan_;
  uint32_t newest_ = 0;
  // Position of the newest shard seen: (frame, block).
  uint32_t newestPosFrame_ = 0;
  int newestPosBlock_ = -1;
  uint64_t fecRecovered_ = 0;
};

// The decoder reference chain guard. Completed frames go in; frames come out
// only in an order the decoder can use: a keyframe newer than the last
// decoded frame, or the frame right after it. Once a frame is lost the gate
// waits for a keyframe and asks for one at most every max(250 ms, 2 x RTT).
class SequenceGate {
 public:
  // Frames waiting longer than this for their predecessor give it up.
  explicit SequenceGate(int64_t reorderDeadlineUs = 250'000) : deadlineUs_(reorderDeadlineUs) {}
  void Push(CompletedFrame f, int64_t nowUs);
  void MarkLost(uint32_t frameSeq);
  // A frame the decoder got another way (over SSH, which is reliable and in
  // order): later UDP frames follow it, older ones are dropped.
  void NoteDecoded(uint32_t frameSeq);
  // Frames to decode now, in order. inProgress (optional) says whether a
  // missing frame is still being reassembled; such a frame is not given up
  // on the reorder deadline (the reassembler expires it instead).
  std::vector<CompletedFrame> Drain(int64_t nowUs, const std::function<bool(uint32_t)>& inProgress = {});
  // True (once per interval) when a keyframe should be requested.
  bool KeyframeRequestDue(int64_t nowUs, int rttMs);
  void SetReorderDeadline(int64_t us) { deadlineUs_ = us; }

  uint32_t lastDecoded() const { return lastDecoded_; }
  bool waitingForKeyframe() const { return waiting_; }
  uint64_t decoded() const { return decoded_; }
  uint64_t discarded() const { return discarded_; }
  uint64_t keyframeRequests() const { return requests_; }

 private:
  struct Pending {
    CompletedFrame frame;
    int64_t sinceUs = 0;
  };
  std::map<uint32_t, Pending> pending_;
  std::map<uint32_t, bool> lost_;
  int64_t deadlineUs_;
  uint32_t lastDecoded_ = 0;
  bool started_ = false;
  bool waiting_ = true;  // nothing decoded yet: the first frame must be a keyframe
  int64_t lastRequestUs_ = INT64_MIN / 2;
  uint64_t decoded_ = 0, discarded_ = 0, requests_ = 0;
};

}  // namespace shs::udp
