// L1-3 test_fec_nack_loss_sim: 30 s of 1080p30 (900 frames: 15 KB P-frames,
// 140 KB keyframes every 4 s) through the real host and client sessions over
// a simulated 100 ms RTT link with 2% and 5% packet loss, uniform and in
// Gilbert-Elliott bursts (mean 2 packets), both directions. Required:
//   2%: >= 99.5% of frames decoded, <= 1 recovery keyframe
//   5%: >= 98.0% of frames decoded
// and never a corrupted frame or a P-frame decoded out of sequence.
#include <cstdio>
#include <deque>
#include <vector>

#include "check.h"
#include "screen_host/udp_fec.h"
#include "screen_host/udp_session.h"
#include "udp_sim.h"

namespace {

using namespace shs::udp;
using shs_test::Bytes;

// Drops packets: uniform, or a two-state Gilbert-Elliott chain whose bad
// state drops everything and lasts 2 packets on average.
class LossModel {
 public:
  LossModel(double p, bool bursty, uint64_t seed)
      : p_(p), bursty_(bursty), rng_(seed * 0x9e3779b97f4a7c15ull + 0x632be59bd9b4e019ull) {
    // Stationary share of the bad state = p with P(bad -> good) = 0.5.
    pGoodToBad_ = p * 0.5 / (1 - p);
  }
  bool Drop() {
    if (!bursty_) return rng_.Uniform() < p_;
    if (bad_)
      bad_ = rng_.Uniform() >= 0.5;
    else
      bad_ = rng_.Uniform() < pGoodToBad_;
    return bad_;
  }

 private:
  double p_;
  bool bursty_;
  shs_test::Rng rng_;
  double pGoodToBad_ = 0;
  bool bad_ = false;
};

struct InFlight {
  int64_t at;
  Bytes bytes;
};

struct SimResult {
  int frames = 0;
  uint64_t decoded = 0;
  int recoveryKeyframes = 0;
  int periodicKeyframes = 0;
  int corrupted = 0;
  int outOfSequence = 0;
  uint64_t sent = 0, dropped = 0, retransmitted = 0, fecBlocks = 0;
  double wireMbps = 0;
};

SimResult RunLossSim(double loss, bool bursty, uint64_t seed) {
  constexpr int kFrames = 900;
  constexpr int64_t kFrameUs = 1'000'000 / 30;
  constexpr int64_t kOneWayUs = 50'000;  // 100 ms RTT
  constexpr int64_t kStepUs = 250;
  constexpr int64_t kClientOffset = 3'000'000'000LL;  // the client's clock is elsewhere
  const Bytes master = shs_test::MasterSecret();
  UdpRateConfig rc;
  rc.minBps = rc.maxBps = rc.startBps = 10'000'000;  // no bottleneck here: loss only
  HostSession host(master.data(), 0x1000 + seed, rc);
  ClientSession client(master.data(), 0x1000 + seed);
  client.SetRttMs(100);
  const int64_t t0 = 1'000'000;
  SimResult r;
  if (!shs_test::Handshake(host, client, t0, t0 + kClientOffset)) return r;
  LossModel down(loss, bursty, seed * 2 + 1), up(loss, bursty, seed * 2 + 2);
  std::deque<InFlight> toClient, toHost;
  uint8_t buf[kMaxDatagram];
  int nextFrame = 1;
  bool forceKey = false;
  uint32_t lastDecoded = 0;
  int64_t nextFeedback = t0;
  const int64_t end = t0 + kFrames * kFrameUs + 1'000'000;
  uint64_t wireBytes = 0;
  for (int64_t now = t0; now < end; now += kStepUs) {
    // Host: frames, keyframe requests, pacing.
    if (host.TakeKeyframeRequest(now)) forceKey = true;
    if (nextFrame <= kFrames && now >= t0 + (nextFrame - 1) * kFrameUs) {
      const bool periodic = (nextFrame - 1) % 120 == 0;
      const bool key = periodic || forceKey;
      if (key && !periodic) ++r.recoveryKeyframes;
      if (periodic) ++r.periodicKeyframes;
      forceKey = false;
      const Bytes env = shs_test::FrameBytes(static_cast<uint32_t>(nextFrame), key ? 140'000 : 15'000);
      FrameInfo fi;
      fi.frameSeq = static_cast<uint32_t>(nextFrame);
      fi.flags = key ? kFlagKeyframe : 0;
      fi.formatEpoch = 1;
      host.SubmitFrame(fi, env.data(), env.size(), now);
      ++nextFrame;
      ++r.frames;
    }
    host.Tick(now);
    for (size_t n; (n = host.Poll(now, buf)) != 0;) {
      ++r.sent;
      wireBytes += n;
      if (down.Drop()) {
        ++r.dropped;
        continue;
      }
      toClient.push_back({now + kOneWayUs, Bytes(buf, buf + n)});
    }
    // Client.
    const int64_t cnow = now + kClientOffset;
    while (!toClient.empty() && toClient.front().at <= now) {
      client.Receive(toClient.front().bytes.data(), toClient.front().bytes.size(), cnow);
      toClient.pop_front();
    }
    for (auto& f : client.TakeDecodable(cnow)) {
      const bool key = (f.flags & kFlagKeyframe) != 0;
      if (!key && f.frameSeq != lastDecoded + 1) ++r.outOfSequence;
      if (f.envelope != shs_test::FrameBytes(f.frameSeq, f.envelope.size())) ++r.corrupted;
      lastDecoded = f.frameSeq;
    }
    const bool urgent = (now % 1000) == 0 && client.HasUrgentFeedback(cnow);
    if (now >= nextFeedback || urgent) {
      const size_t n = client.MakeFeedback(cnow, 100, buf);
      if (!up.Drop()) toHost.push_back({now + kOneWayUs, Bytes(buf, buf + n)});
      if (now >= nextFeedback) nextFeedback = now + 50'000;
    }
    while (!toHost.empty() && toHost.front().at <= now) {
      std::vector<uint8_t> reply;
      host.Receive(toHost.front().bytes.data(), toHost.front().bytes.size(), shs_test::ClientEndpoint(), now, &reply);
      toHost.pop_front();
    }
  }
  r.decoded = client.gate().decoded();
  r.retransmitted = host.retransmitted();
  r.fecBlocks = client.reassembler().fecRecoveredBlocks();
  r.wireMbps = static_cast<double>(wireBytes) * 8 / (kFrames / 30.0) / 1e6;
  return r;
}

void Report(const char* name, double loss, const SimResult& r) {
  std::printf("L1-3 %s %.0f%% loss, 100 ms RTT: %llu/%d frames decoded (%.2f%%), recovery keyframes %d "
              "(periodic %d), corrupted %d, out of sequence %d; %llu datagrams, %llu lost, %llu retransmitted, "
              "%llu blocks rebuilt by FEC, %.2f Mbps on the wire\n",
              name, loss * 100, static_cast<unsigned long long>(r.decoded), r.frames,
              100.0 * static_cast<double>(r.decoded) / r.frames, r.recoveryKeyframes, r.periodicKeyframes,
              r.corrupted, r.outOfSequence, static_cast<unsigned long long>(r.sent),
              static_cast<unsigned long long>(r.dropped), static_cast<unsigned long long>(r.retransmitted),
              static_cast<unsigned long long>(r.fecBlocks), r.wireMbps);
}

TEST(TestFecNackLoss2Percent) {
  for (bool bursty : {false, true}) {
    const SimResult r = RunLossSim(0.02, bursty, bursty ? 22 : 21);
    Report(bursty ? "Gilbert-Elliott" : "uniform", 0.02, r);
    CHECK(r.frames == 900);
    CHECK(static_cast<double>(r.decoded) >= 0.995 * r.frames);
    CHECK(r.recoveryKeyframes <= 1);
    CHECK(r.corrupted == 0);
    CHECK(r.outOfSequence == 0);
    CHECK(r.dropped > 0);
  }
}

TEST(TestFecNackLoss5Percent) {
  for (bool bursty : {false, true}) {
    const SimResult r = RunLossSim(0.05, bursty, bursty ? 52 : 51);
    Report(bursty ? "Gilbert-Elliott" : "uniform", 0.05, r);
    CHECK(r.frames == 900);
    CHECK(static_cast<double>(r.decoded) >= 0.98 * r.frames);
    CHECK(r.corrupted == 0);
    CHECK(r.outOfSequence == 0);
  }
}

// What the FEC and NACKs buy: the same 5% link without them.
TEST(TestRawFragmentationBaseline) {
  shs_test::Rng rng(5);
  int pOk = 0, iOk = 0;
  for (int i = 0; i < 10'000; ++i) {
    bool ok = true;
    for (int s = 0; s < 14; ++s) ok &= rng.Uniform() >= 0.05;
    pOk += ok;
    ok = true;
    for (int s = 0; s < 123; ++s) ok &= rng.Uniform() >= 0.05;
    iOk += ok;
  }
  std::printf("L1-3 baseline without FEC at 5%%: %.1f%% of P-frames and %.2f%% of keyframes arrive whole\n",
              pOk / 100.0, iOk / 100.0);
  CHECK(pOk < 6000);
  CHECK(iOk < 100);
}

// Reassembler and gate details the simulation relies on.
TEST(TestSequenceGateAndNackSelector) {
  // Gate: P-frames only right after the last decoded frame.
  SequenceGate g(30'000);
  auto frame = [](uint32_t seq, bool key) {
    CompletedFrame f;
    f.frameSeq = seq;
    f.flags = key ? kFlagKeyframe : 0;
    return f;
  };
  g.Push(frame(2, false), 0);  // nothing before the first keyframe
  CHECK(g.Drain(0).empty());
  g.Push(frame(3, true), 0);
  auto out = g.Drain(0);
  CHECK(out.size() == 1 && out[0].frameSeq == 3);
  g.Push(frame(5, false), 1000);  // 4 is missing: hold 5
  CHECK(g.Drain(1000).empty());
  g.Push(frame(4, false), 2000);
  out = g.Drain(2000);
  CHECK(out.size() == 2 && out[0].frameSeq == 4 && out[1].frameSeq == 5);
  g.Push(frame(7, false), 3000);  // 6 never comes
  CHECK(g.Drain(10'000).empty());
  CHECK(!g.waitingForKeyframe());
  CHECK(g.Drain(40'000).empty());  // deadline passed: 6 is lost, 7 is useless
  CHECK(g.waitingForKeyframe());
  CHECK(g.KeyframeRequestDue(40'000, 100));
  CHECK(!g.KeyframeRequestDue(200'000, 100));  // at most every max(250 ms, 2 x RTT)
  CHECK(g.KeyframeRequestDue(290'000, 100));
  g.Push(frame(8, false), 300'000);
  CHECK(g.Drain(300'000).empty());
  g.Push(frame(9, true), 300'000);
  out = g.Drain(300'000);
  CHECK(out.size() == 1 && out[0].frameSeq == 9 && !g.waitingForKeyframe());
  CHECK(!g.KeyframeRequestDue(900'000, 100));

  // NACKs: just enough to reach k, once each, never above 120 ms RTT.
  FrameInfo fi;
  fi.frameSeq = 1;
  const Bytes env = shs_test::FrameBytes(1, 10 * kShardStride);
  auto shards = Packetize(fi, env.data(), env.size(), FecParams{10, 2});
  CHECK(shards.size() == 12);
  Reassembler r;
  // Lose data shards 1, 2, 3 and 4 and parity 11: 7 of 12 arrive, 3 short.
  for (size_t i = 0; i < shards.size(); ++i) {
    if (i >= 1 && i <= 4) continue;
    if (i == 11) continue;
    CHECK(r.OnShard(shards[i].inner.data(), shards[i].inner.size(), 0));
  }
  CHECK(r.CollectNacks(5'000, 100).empty());  // too early
  CHECK(r.CollectNacks(20'000, 150).empty());  // RTT too long
  auto nacks = r.CollectNacks(20'000, 100);
  CHECK(nacks.size() == 3);
  CHECK(nacks.size() == 3 && nacks[0].shardIdx == 1 && nacks[1].shardIdx == 2 && nacks[2].shardIdx == 3);
  CHECK(r.CollectNacks(40'000, 100).empty());  // not again before 1.5 x RTT + 20 ms
  nacks = r.CollectNacks(190'000, 100);         // unanswered: once more, plus one spare
  CHECK(nacks.size() == 4 && nacks[0].shardIdx == 1 && nacks[3].shardIdx == 4);
  // Not a third time: only the spare, shard 4, may be asked for again.
  nacks = r.CollectNacks(400'000, 100);
  CHECK(nacks.size() == 1 && nacks[0].shardIdx == 4);
  CHECK(r.OnShard(shards[2].inner.data(), shards[2].inner.size(), 50'000));
  CHECK(r.OnShard(shards[3].inner.data(), shards[3].inner.size(), 50'000));
  CHECK(r.TakeCompleted().empty());
  CHECK(r.OnShard(shards[1].inner.data(), shards[1].inner.size(), 50'000));
  auto done = r.TakeCompleted();
  CHECK(done.size() == 1 && done[0].envelope == env && done[0].usedParity);
  // Duplicates of a finished frame are ignored.
  CHECK(r.OnShard(shards[4].inner.data(), shards[4].inner.size(), 60'000));
  CHECK(r.TakeCompleted().empty());
  // A shard that contradicts its frame is refused.
  auto bad = shards[0].inner;
  bad[4] ^= 1;  // frame_total_len
  Reassembler r2;
  CHECK(r2.OnShard(shards[0].inner.data(), shards[0].inner.size(), 0));
  CHECK(!r2.OnShard(bad.data(), bad.size(), 0));
}

TEST(TestCauchyRsAnyKOfN) {
  // Every erasure pattern with up to m losses, for a few shapes, and the
  // largest one (k = 32, m = 12) with random patterns.
  shs_test::Rng rng(99);
  struct Shape {
    int k, m;
  };
  for (Shape sh : {Shape{1, 1}, Shape{4, 2}, Shape{8, 4}, Shape{15, 3}, Shape{32, 12}}) {
    const size_t len = 37;
    std::vector<Bytes> data;
    std::vector<size_t> lens;
    std::vector<const uint8_t*> dp;
    for (int i = 0; i < sh.k; ++i) {
      data.push_back(rng.Fill(i == sh.k - 1 ? 11 : len));
      lens.push_back(data.back().size());
    }
    for (auto& d : data) dp.push_back(d.data());
    std::vector<Bytes> parity(static_cast<size_t>(sh.m), Bytes(len));
    std::vector<uint8_t*> pp;
    for (auto& p : parity) pp.push_back(p.data());
    CHECK(FecEncode(sh.k, sh.m, dp.data(), lens.data(), len, pp.data()));
    const int n = sh.k + sh.m;
    const int trials = n <= 12 ? (1 << n) : 3000;
    for (int t = 0; t < trials; ++t) {
      uint64_t mask = 0;
      if (n <= 12) {
        mask = static_cast<uint64_t>(t);
      } else {
        for (int e = 0; e < sh.m; ++e) mask |= uint64_t{1} << (rng.Next() % static_cast<uint64_t>(n));
      }
      int lostData = 0, parityLeft = 0;
      for (int i = 0; i < n; ++i) {
        const bool gone = ((mask >> i) & 1) != 0;
        if (i < sh.k) lostData += gone;
        else parityLeft += !gone;
      }
      std::vector<Bytes> shards;
      bool present[44];
      for (int i = 0; i < n; ++i) {
        Bytes s = i < sh.k ? data[static_cast<size_t>(i)] : parity[static_cast<size_t>(i - sh.k)];
        s.resize(len, 0);
        present[i] = !((mask >> i) & 1);
        if (!present[i]) s.assign(len, 0xcc);
        shards.push_back(s);
      }
      std::vector<uint8_t*> ptrs;
      for (auto& s : shards) ptrs.push_back(s.data());
      const bool ok = FecDecode(sh.k, sh.m, ptrs.data(), present, len);
      CHECK(ok == (lostData <= parityLeft));
      if (!ok) continue;
      for (int i = 0; i < sh.k; ++i) {
        Bytes want = data[static_cast<size_t>(i)];
        want.resize(len, 0);
        CHECK(shards[static_cast<size_t>(i)] == want);
      }
    }
  }
  // GF(2^8) sanity.
  for (int a = 1; a < 256; ++a) CHECK(GfMul(static_cast<uint8_t>(a), GfInv(static_cast<uint8_t>(a))) == 1);
  CHECK(GfMul(2, 0x80) == 0x1d);  // x * x^7 = x^8 = 0x11d - 0x100
}

}  // namespace
