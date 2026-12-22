#include "screen_host/udp_sharder.h"

#include <algorithm>
#include <cstring>

#include "screen_host/udp_fec.h"

namespace shs::udp {

namespace {
constexpr size_t kMaxPending = 256;
constexpr uint8_t kMaxNacksPerShard = 2;
}  // namespace

int FecTier(double loss) {
  if (loss < 0.003) return 0;
  if (loss <= 0.025) return 1;
  return 2;
}

FecParams ScheduleFec(double loss, bool keyframe) {
  switch (FecTier(loss)) {
    case 0:
      return keyframe ? FecParams{16, 2} : FecParams{16, 1};
    case 1:
      return keyframe ? FecParams{12, 4} : FecParams{15, 3};
    default:
      return keyframe ? FecParams{8, 4} : FecParams{10, 4};
  }
}

double FecOverhead(double loss) {
  const FecParams p = ScheduleFec(loss, false);
  return static_cast<double>(p.m) / p.maxK;
}

namespace {

// Block b's first data shard and size for n data shards in `blocks` blocks.
int BlockStart(int n, int blocks, int b) { return b * (n / blocks) + std::min(b, n % blocks); }
int BlockSize(int n, int blocks, int b) { return n / blocks + (b < n % blocks ? 1 : 0); }

int DataShards(size_t len) { return static_cast<int>((len + kShardStride - 1) / kShardStride); }

}  // namespace

std::vector<int> PlanBlocks(int dataShards, int maxK) {
  if (dataShards <= 0) return {};
  maxK = std::clamp(maxK, 1, kMaxDataShards);
  if ((dataShards + maxK - 1) / maxK > 255) maxK = (dataShards + 254) / 255;
  if (maxK > kMaxDataShards) return {};
  const int blocks = (dataShards + maxK - 1) / maxK;
  std::vector<int> ks(static_cast<size_t>(blocks));
  for (int b = 0; b < blocks; ++b) ks[static_cast<size_t>(b)] = BlockSize(dataShards, blocks, b);
  return ks;
}

std::vector<ShardPacket> Packetize(const FrameInfo& frame, const uint8_t* envelope, size_t len, FecParams fec) {
  std::vector<ShardPacket> out;
  if (len == 0 || len > UINT32_MAX) return out;
  const int n = DataShards(len);
  const auto plan = PlanBlocks(n, fec.maxK);
  if (plan.empty()) return out;
  const int blocks = static_cast<int>(plan.size());
  const int m = std::clamp(fec.m, 0, kMaxParityShards);
  out.reserve(static_cast<size_t>(n + blocks * m));
  VideoShardHeader h;
  h.frameSeq = frame.frameSeq;
  h.frameTotalLen = static_cast<uint32_t>(len);
  h.captureDelta100us = frame.captureDelta100us;
  h.formatEpoch = frame.formatEpoch;
  h.regionEpoch = frame.regionEpoch;
  h.flags = frame.flags;
  h.totalBlocks = static_cast<uint8_t>(blocks);
  for (int b = 0; b < blocks; ++b) {
    const int k = plan[static_cast<size_t>(b)];
    const int start = BlockStart(n, blocks, b);
    h.blockIdx = static_cast<uint8_t>(b);
    h.blockK = static_cast<uint8_t>(k);
    h.blockM = static_cast<uint8_t>(m);
    const uint8_t* data[kMaxDataShards];
    size_t dataLen[kMaxDataShards];
    size_t shardLen = 0;
    for (int i = 0; i < k; ++i) {
      const size_t off = static_cast<size_t>(start + i) * kShardStride;
      data[i] = envelope + off;
      dataLen[i] = std::min(kShardStride, len - off);
      shardLen = std::max(shardLen, dataLen[i]);
      ShardPacket p;
      p.type = PacketType::kVideoShard;
      h.shardIdx = static_cast<uint8_t>(i);
      p.header = h;
      p.inner.resize(kShardHeaderSize + dataLen[i]);
      EncodeShardHeader(h, p.inner.data());
      std::memcpy(p.inner.data() + kShardHeaderSize, data[i], dataLen[i]);
      out.push_back(std::move(p));
    }
    if (m == 0) continue;
    std::vector<std::vector<uint8_t>> parity(static_cast<size_t>(m), std::vector<uint8_t>(shardLen));
    uint8_t* parityPtr[kMaxParityShards];
    for (int j = 0; j < m; ++j) parityPtr[j] = parity[static_cast<size_t>(j)].data();
    FecEncode(k, m, data, dataLen, shardLen, parityPtr);
    for (int j = 0; j < m; ++j) {
      ShardPacket p;
      p.type = PacketType::kFecShard;
      h.shardIdx = static_cast<uint8_t>(k + j);
      p.header = h;
      p.inner.resize(kShardHeaderSize + shardLen);
      EncodeShardHeader(h, p.inner.data());
      std::memcpy(p.inner.data() + kShardHeaderSize, parityPtr[j], shardLen);
      out.push_back(std::move(p));
    }
  }
  return out;
}

void RetransmitRing::Store(const ShardPacket& p) {
  slots_[next_].used = true;
  slots_[next_].packet = p;
  next_ = (next_ + 1) % kSlots;
}

const ShardPacket* RetransmitRing::Find(uint32_t frameSeq, uint8_t blockIdx, uint8_t shardIdx) const {
  for (const auto& s : slots_) {
    if (s.used && s.packet.header.frameSeq == frameSeq && s.packet.header.blockIdx == blockIdx &&
        s.packet.header.shardIdx == shardIdx)
      return &s.packet;
  }
  return nullptr;
}

bool Reassembler::OnShard(const uint8_t* inner, size_t len, int64_t nowUs) {
  const auto hdr = DecodeShardHeader(inner, len);
  if (!hdr) return false;
  const VideoShardHeader& h = *hdr;
  const uint32_t seq = h.frameSeq;
  if (newest_ && static_cast<int32_t>(newest_ - seq) > static_cast<int32_t>(maxSpan_)) return false;
  if (finished_.count(seq)) return true;  // late duplicate or retransmission
  const int n = DataShards(h.frameTotalLen);
  auto it = frames_.find(seq);
  if (it == frames_.end()) {
    const int blocks = h.totalBlocks;
    if (n < blocks) return false;
    Frame f;
    f.first = h;
    f.firstArrivalUs = nowUs;
    f.blocks.resize(static_cast<size_t>(blocks));
    for (int b = 0; b < blocks; ++b) {
      Block& blk = f.blocks[static_cast<size_t>(b)];
      blk.k = BlockSize(n, blocks, b);
      const int start = BlockStart(n, blocks, b);
      size_t longest = 0;
      for (int i = 0; i < blk.k; ++i) {
        const size_t off = static_cast<size_t>(start + i) * kShardStride;
        longest = std::max(longest, std::min(kShardStride, static_cast<size_t>(h.frameTotalLen) - off));
      }
      blk.shardLen = longest;
      blk.m = -1;
      blk.shards.resize(static_cast<size_t>(blk.k + kMaxParityShards));
      blk.nackCount.assign(static_cast<size_t>(blk.k), 0);
      blk.lastNackUs.assign(static_cast<size_t>(blk.k), 0);
    }
    it = frames_.emplace(seq, std::move(f)).first;
    if (!newest_ || static_cast<int32_t>(seq - newest_) > 0) newest_ = seq;
  }
  Frame& f = it->second;
  if (h.frameTotalLen != f.first.frameTotalLen || h.totalBlocks != f.first.totalBlocks ||
      h.flags != f.first.flags || h.formatEpoch != f.first.formatEpoch || h.regionEpoch != f.first.regionEpoch)
    return false;
  Block& blk = f.blocks[h.blockIdx];
  if (h.blockK != blk.k) return false;
  if (blk.m < 0) blk.m = h.blockM;
  if (h.blockM != blk.m) return false;
  if (blk.done) return true;
  const size_t payload = len - kShardHeaderSize;
  const bool parity = h.shardIdx >= blk.k;
  if (parity) {
    if (payload != blk.shardLen) return false;
  } else {
    const int start = BlockStart(n, h.totalBlocks, h.blockIdx);
    const size_t off = static_cast<size_t>(start + h.shardIdx) * kShardStride;
    if (payload != std::min(kShardStride, static_cast<size_t>(h.frameTotalLen) - off)) return false;
  }
  auto& slot = blk.shards[h.shardIdx];
  if (!slot.empty()) return true;  // duplicate
  slot.assign(blk.shardLen, 0);
  std::memcpy(slot.data(), inner + kShardHeaderSize, payload);
  ++blk.received;
  blk.lastArrivalUs = nowUs;
  f.lastArrivalUs = nowUs;
  f.lastSendMicros = h.sendMicros;
  // Shards leave block by block, so a later position means earlier blocks
  // have had all their shards sent.
  if (static_cast<int32_t>(seq - newestPosFrame_) > 0 || (seq == newestPosFrame_ && h.blockIdx > newestPosBlock_) ||
      newestPosBlock_ < 0) {
    newestPosFrame_ = seq;
    newestPosBlock_ = h.blockIdx;
  }
  if (blk.received >= blk.k) {
    bool anyMissing = false;
    for (int i = 0; i < blk.k; ++i) anyMissing |= blk.shards[static_cast<size_t>(i)].empty();
    if (anyMissing) {
      const int total = blk.k + blk.m;
      uint8_t* ptrs[kMaxDataShards + kMaxParityShards];
      bool present[kMaxDataShards + kMaxParityShards];
      for (int i = 0; i < total; ++i) {
        auto& s = blk.shards[static_cast<size_t>(i)];
        present[i] = !s.empty();
        if (s.empty()) s.assign(blk.shardLen, 0);
        ptrs[i] = s.data();
      }
      if (!FecDecode(blk.k, blk.m, ptrs, present, blk.shardLen)) return false;
      for (int i = blk.k; i < total; ++i)
        if (!present[i]) blk.shards[static_cast<size_t>(i)].clear();
      f.usedParity = true;
      ++fecRecovered_;
    }
    blk.done = true;
    ++f.blocksDone;
    if (f.blocksDone == static_cast<int>(f.blocks.size())) {
      Finish(seq, f, nowUs);
      frames_.erase(it);
    }
  }
  return true;
}

bool Reassembler::Finish(uint32_t seq, Frame& f, int64_t nowUs) {
  CompletedFrame c;
  c.frameSeq = seq;
  c.flags = f.first.flags;
  c.formatEpoch = f.first.formatEpoch;
  c.regionEpoch = f.first.regionEpoch;
  c.lastSendMicros = f.lastSendMicros;
  c.lastArrivalUs = f.lastArrivalUs;
  c.completedUs = nowUs;
  c.usedParity = f.usedParity;
  c.envelope.reserve(f.first.frameTotalLen);
  const int n = DataShards(f.first.frameTotalLen);
  const int blocks = static_cast<int>(f.blocks.size());
  for (int b = 0; b < blocks; ++b) {
    const Block& blk = f.blocks[static_cast<size_t>(b)];
    const int start = BlockStart(n, blocks, b);
    for (int i = 0; i < blk.k; ++i) {
      const size_t off = static_cast<size_t>(start + i) * kShardStride;
      const size_t want = std::min(kShardStride, static_cast<size_t>(f.first.frameTotalLen) - off);
      const auto& s = blk.shards[static_cast<size_t>(i)];
      c.envelope.insert(c.envelope.end(), s.begin(), s.begin() + static_cast<std::ptrdiff_t>(want));
    }
  }
  completed_.push_back(std::move(c));
  finished_[seq] = true;
  // Forget frames far behind the newest.
  while (!finished_.empty() && static_cast<int32_t>(newest_ - finished_.begin()->first) > static_cast<int32_t>(maxSpan_))
    finished_.erase(finished_.begin());
  return true;
}

std::vector<CompletedFrame> Reassembler::TakeCompleted() {
  std::vector<CompletedFrame> out;
  out.swap(completed_);
  return out;
}

std::vector<NackEntry> Reassembler::CollectNacks(int64_t nowUs, int rttMs, size_t max) {
  std::vector<NackEntry> out;
  if (rttMs > 120) return out;
  const int64_t retryUs = 1'500LL * rttMs + 20'000;
  for (auto& [seq, f] : frames_) {
    for (size_t b = 0; b < f.blocks.size() && out.size() < max; ++b) {
      Block& blk = f.blocks[b];
      if (blk.done) continue;
      const bool passed = static_cast<int32_t>(newestPosFrame_ - seq) > 0 ||
                          (newestPosFrame_ == seq && newestPosBlock_ > static_cast<int>(b));
      const int64_t last = blk.received ? blk.lastArrivalUs : f.lastArrivalUs;
      if (!passed && nowUs - last < 12'000) continue;
      // A request is outstanding until its answer had time to come back; then
      // the shard may be asked for once more.
      int outstanding = 0;
      for (int i = 0; i < blk.k; ++i) {
        const size_t si = static_cast<size_t>(i);
        if (blk.shards[si].empty() && blk.nackCount[si] > 0 && nowUs - blk.lastNackUs[si] < retryUs) ++outstanding;
      }
      int need = blk.k - blk.received - outstanding;
      // A block that needs a second round lost a retransmission or a NACK:
      // ask for one shard more than the minimum, once, so a single burst
      // cannot sink the retry as well.
      if (need > 0 && blk.rounds > 0 && !blk.extraAsked) {
        ++need;
        blk.extraAsked = true;
      }
      if (need > 0) ++blk.rounds;
      for (int i = 0; i < blk.k && need > 0 && out.size() < max; ++i) {
        const size_t si = static_cast<size_t>(i);
        if (!blk.shards[si].empty() || blk.nackCount[si] >= kMaxNacksPerShard) continue;
        if (blk.nackCount[si] > 0 && nowUs - blk.lastNackUs[si] < retryUs) continue;
        ++blk.nackCount[si];
        blk.lastNackUs[si] = nowUs;
        out.push_back(NackEntry{seq, static_cast<uint8_t>(b), static_cast<uint8_t>(i)});
        --need;
      }
    }
    if (out.size() >= max) break;
  }
  return out;
}

bool Reassembler::StillMissing(const NackEntry& e) const {
  auto it = frames_.find(e.frameSeq);
  if (it == frames_.end() || static_cast<size_t>(e.blockIdx) >= it->second.blocks.size()) return false;
  const Block& blk = it->second.blocks[e.blockIdx];
  return !blk.done && e.shardIdx < blk.k && blk.shards[e.shardIdx].empty();
}

std::vector<uint32_t> Reassembler::Expire(int64_t nowUs, int64_t deadlineUs) {
  std::vector<uint32_t> out;
  for (auto it = frames_.begin(); it != frames_.end();) {
    if (nowUs - it->second.lastArrivalUs >= deadlineUs) {
      out.push_back(it->first);
      finished_[it->first] = false;
      it = frames_.erase(it);
    } else {
      ++it;
    }
  }
  return out;
}

void SequenceGate::Push(CompletedFrame f, int64_t nowUs) {
  const uint32_t seq = f.frameSeq;
  if (started_ && static_cast<int32_t>(seq - lastDecoded_) <= 0) {
    ++discarded_;
    return;
  }
  if (pending_.count(seq)) return;
  pending_[seq] = Pending{std::move(f), nowUs};
}

void SequenceGate::NoteDecoded(uint32_t frameSeq) {
  if (started_ && static_cast<int32_t>(frameSeq - lastDecoded_) <= 0) return;
  lastDecoded_ = frameSeq;
  started_ = true;
  waiting_ = false;
  while (!pending_.empty() && static_cast<int32_t>(pending_.begin()->first - frameSeq) <= 0) {
    pending_.erase(pending_.begin());
    ++discarded_;
  }
  while (!lost_.empty() && static_cast<int32_t>(lost_.begin()->first - frameSeq) <= 0) lost_.erase(lost_.begin());
}

void SequenceGate::MarkLost(uint32_t frameSeq) {
  if (!started_ || static_cast<int32_t>(frameSeq - lastDecoded_) > 0) lost_[frameSeq] = true;
}

std::vector<CompletedFrame> SequenceGate::Drain(int64_t nowUs, const std::function<bool(uint32_t)>& inProgress) {
  std::vector<CompletedFrame> out;
  auto take = [&](std::map<uint32_t, Pending>::iterator it) {
    // Everything older than the frame being decoded is useless now.
    for (auto p = pending_.begin(); p != it;) {
      ++discarded_;
      p = pending_.erase(p);
    }
    lastDecoded_ = it->first;
    started_ = true;
    waiting_ = false;
    ++decoded_;
    out.push_back(std::move(it->second.frame));
    pending_.erase(it);
    while (!lost_.empty() && static_cast<int32_t>(lost_.begin()->first - lastDecoded_) <= 0) lost_.erase(lost_.begin());
  };
  auto firstKeyframe = [&]() {
    for (auto it = pending_.begin(); it != pending_.end(); ++it)
      if (it->second.frame.flags & kFlagKeyframe) return it;
    return pending_.end();
  };
  for (;;) {
    if (waiting_) {
      auto key = firstKeyframe();
      if (key != pending_.end()) {
        take(key);
        continue;
      }
      // Keep the frames: a keyframe still being reassembled (or retransmitted)
      // may come before them and make them decodable. Bound the backlog.
      while (pending_.size() > kMaxPending) {
        pending_.erase(pending_.begin());
        ++discarded_;
      }
      break;
    }
    const uint32_t next = lastDecoded_ + 1;
    auto it = pending_.find(next);
    if (it != pending_.end()) {
      take(it);
      continue;
    }
    auto key = firstKeyframe();
    if (key != pending_.end()) {
      take(key);
      continue;
    }
    const bool stale = !pending_.empty() && nowUs - pending_.begin()->second.sinceUs >= deadlineUs_ &&
                       !(inProgress && inProgress(next));
    if (lost_.count(next) || stale) {
      waiting_ = true;
      continue;
    }
    break;
  }
  return out;
}

bool SequenceGate::KeyframeRequestDue(int64_t nowUs, int rttMs) {
  if (!waiting_) return false;
  if (!started_) {
    // Before the first keyframe: only once a frame was lost or had to be
    // thrown away for want of one.
    if (discarded_ == 0 && lost_.empty()) return false;
  }
  const int64_t interval = std::max<int64_t>(250'000, 2'000LL * rttMs);
  if (nowUs - lastRequestUs_ < interval) return false;
  lastRequestUs_ = nowUs;
  ++requests_;
  return true;
}

}  // namespace shs::udp
