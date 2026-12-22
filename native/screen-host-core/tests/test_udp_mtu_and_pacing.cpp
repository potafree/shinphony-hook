// L1-2 test_udp_mtu_and_pacing: a 250 KB QP-24 refine keyframe with inline
// Region and VideoFormat goes out in datagrams of at most 1200 bytes, in
// bursts of at most 8 packets (9.6 KB) per 1.5 ms pacer tick, and arrives
// intact. Also: anti-amplification (no video before path validation) and
// the small-frame zero-delay path.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "check.h"
#include "screen_host/udp_pacer.h"
#include "screen_host/udp_session.h"
#include "udp_sim.h"

namespace {

using namespace shs::udp;
using shs_test::Bytes;

InlineMeta HevcMeta() {
  InlineMeta m;
  m.regionX = 480;
  m.regionY = 270;
  m.regionW = 960;
  m.regionH = 540;
  m.codec = 1;
  m.parameterSets = {shs_test::Rng(1).Fill(24), shs_test::Rng(2).Fill(60), shs_test::Rng(3).Fill(12)};
  return m;
}

struct TickStats {
  int packets = 0;
  size_t maxDatagram = 0;
  int maxPacketsPerTick = 0;
  size_t maxBytesPerTick = 0;
  int64_t firstUs = -1, lastUs = -1;
  int ticks = 0;
};

// Drives the host's pacer on a 1.5 ms timer and hands every datagram to the
// client.
TickStats DrainOnTicks(HostSession& host, ClientSession& client, int64_t startUs, int64_t clientOffsetUs) {
  TickStats s;
  uint8_t buf[kMaxDatagram];
  for (int64_t now = startUs; now < startUs + 2'000'000; now += 1500) {
    int packets = 0;
    size_t bytes = 0;
    for (;;) {
      const size_t n = host.Poll(now, buf);
      if (!n) break;
      ++packets;
      bytes += n;
      s.maxDatagram = std::max(s.maxDatagram, n);
      client.Receive(buf, n, now + clientOffsetUs);
    }
    if (packets) {
      if (s.firstUs < 0) s.firstUs = now;
      s.lastUs = now;
      ++s.ticks;
    }
    s.packets += packets;
    s.maxPacketsPerTick = std::max(s.maxPacketsPerTick, packets);
    s.maxBytesPerTick = std::max(s.maxBytesPerTick, bytes);
    if (host.pacer().queued() == 0) break;
  }
  return s;
}

TEST(TestRefineKeyframeMtuAndPacing) {
  const Bytes master = shs_test::MasterSecret();
  UdpRateConfig rc;
  rc.startBps = 6'000'000;
  for (double loss : {0.0, 0.01, 0.05}) {
    HostSession host(master.data(), 0x1234, rc);
    ClientSession client(master.data(), 0x1234);
    const int64_t t0 = 10'000'000, offset = 777'000'123;
    CHECK(shs_test::Handshake(host, client, t0, t0 + offset));
    // Loss only steers the FEC tier here: feed the controller that loss.
    for (int i = 0; i < 60; ++i) {
      MediaFeedback f;
      f.lossQ16 = static_cast<uint16_t>(loss * 65535);
      f.receivedKbps = 6000;
      host.OnFeedback(f, t0 - 3'000'000 + i * 50'000);
    }
    const InlineMeta meta = HevcMeta();
    const Bytes sample = shs_test::FrameBytes(1, 250'000);
    const Bytes env = BuildFrameEnvelope(&meta, sample.data(), sample.size());
    FrameInfo fi;
    fi.frameSeq = 1;
    fi.flags = kFlagKeyframe | kFlagRefine | kFlagInlineMeta;
    fi.formatEpoch = 1;
    fi.regionEpoch = 1;
    CHECK(host.SubmitFrame(fi, env.data(), env.size(), t0));
    const size_t queued = host.pacer().queued();
    const TickStats s = DrainOnTicks(host, client, t0, offset);
    const auto frames = client.TakeDecodable(t0 + offset + 2'000'000);
    const FecParams fec = ScheduleFec(host.rate().lossEwma(), true);
    std::printf("L1-2 250 KB refine IDR + inline meta, loss %.0f%% (k<=%d, m=%d): %d datagrams, max %zu B, "
                "max %d packets / %zu B per 1.5 ms tick, spread %.1f ms over %d ticks\n",
                loss * 100, fec.maxK, fec.m, s.packets, s.maxDatagram, s.maxPacketsPerTick, s.maxBytesPerTick,
                (s.lastUs - s.firstUs) / 1000.0, s.ticks);
    CHECK(static_cast<size_t>(s.packets) == queued);
    CHECK(s.maxDatagram <= kMaxDatagram);
    CHECK(s.maxPacketsPerTick <= 8);
    CHECK(s.maxBytesPerTick <= 9600);
    // 1.5 x 6 Mbps = 9 Mbps: the keyframe is spread over time, not one burst.
    CHECK(s.ticks > 50);
    CHECK(frames.size() == 1);
    if (frames.size() == 1) {
      CHECK(frames[0].envelope == env);
      const auto view = SplitFrameEnvelope(frames[0].flags, frames[0].envelope.data(), frames[0].envelope.size());
      CHECK(view && view->meta && *view->meta == meta);
      CHECK(view && view->sampleLen == sample.size());
      CHECK((frames[0].flags & (kFlagKeyframe | kFlagRefine | kFlagInlineMeta)) ==
            (kFlagKeyframe | kFlagRefine | kFlagInlineMeta));
    }
  }
}

TEST(TestPacerBurstBoundAndSmallFrames) {
  // A full queue of mixed sizes: never more than 8 packets or 9600 bytes in
  // any 1.5 ms tick, at any rate.
  for (int64_t bps : {500'000LL, 6'000'000LL, 40'000'000LL, 200'000'000LL}) {
    Pacer p(bps);
    shs_test::Rng rng(static_cast<uint64_t>(bps));
    for (int i = 0; i < 2000; ++i) {
      PacedPacket pk;
      pk.inner.resize(static_cast<size_t>(16 + rng.Next() % (kMaxInner - 15)));
      pk.keyframe = (i / 200) % 2 == 0;
      p.Enqueue(std::move(pk));
    }
    int maxPackets = 0;
    size_t maxBytes = 0;
    int64_t now = 0;
    while (p.queued() && now < 120'000'000) {
      int packets = 0;
      size_t bytes = 0;
      PacedPacket out;
      while (p.Pop(now, &out)) {
        ++packets;
        bytes += out.wireSize();
      }
      maxPackets = std::max(maxPackets, packets);
      maxBytes = std::max(maxBytes, bytes);
      now += 1500;
    }
    CHECK(p.queued() == 0);
    CHECK(maxPackets <= 8);
    CHECK(maxBytes <= Pacer::kBurstBytes);
  }
  // A small P-frame (<= 8 packets) leaves in the first tick: no added delay.
  const Bytes master = shs_test::MasterSecret();
  HostSession host(master.data(), 9, UdpRateConfig{});
  ClientSession client(master.data(), 9);
  CHECK(shs_test::Handshake(host, client, 1'000'000, 1'000'000));
  const Bytes p = shs_test::FrameBytes(2, 6000);
  FrameInfo fi;
  fi.frameSeq = 1;
  fi.flags = kFlagKeyframe;
  CHECK(host.SubmitFrame(fi, p.data(), p.size(), 1'000'000));
  CHECK(host.pacer().queued() <= 8);
  const TickStats s = DrainOnTicks(host, client, 1'000'000, 0);
  CHECK(s.ticks == 1);
  CHECK(client.TakeDecodable(1'010'000).size() == 1);
  // Keyframe pacing is 1.5 x, normal pacing 1.25 x the target.
  Pacer rates(4'000'000);
  PacedPacket k;
  k.keyframe = true;
  k.inner.resize(100);
  CHECK(rates.RateBytesPerSecond() == 1.25 * 4'000'000 / 8);
  rates.Enqueue(k);
  CHECK(rates.RateBytesPerSecond() == 1.5 * 4'000'000 / 8);
  rates.SetAckedReceiveBps(1'000'000);  // cap max(8 Mbps, 1.5 x acked) does not bind at 6 Mbps
  CHECK(rates.RateBytesPerSecond() == 1.5 * 4'000'000 / 8);
  rates.SetTargetBps(20'000'000);
  CHECK(rates.RateBytesPerSecond() == 1.25 * 20'000'000 / 8);  // capped at 8 Mbps, but never below 1.25 x
}

TEST(TestNoVideoBeforePathValidation) {
  const Bytes master = shs_test::MasterSecret();
  HostSession host(master.data(), 77, UdpRateConfig{});
  ClientSession client(master.data(), 77);
  const Bytes p = shs_test::FrameBytes(3, 3000);
  FrameInfo fi;
  fi.frameSeq = 1;
  fi.flags = kFlagKeyframe;
  uint8_t buf[kMaxDatagram];
  // Nothing before a probe; a probe alone is not enough.
  CHECK(!host.SubmitFrame(fi, p.data(), p.size(), 0));
  CHECK(host.Poll(0, buf) == 0);
  CHECK(host.MakeHeartbeat(0, buf) == 0);
  const size_t n = client.MakeProbe(42, 0, buf);
  CHECK(n == kOverhead + kProbeInnerSize);  // 100 bytes
  std::vector<uint8_t> reply;
  CHECK(host.Receive(buf, n, shs_test::ClientEndpoint(), 0, &reply) == HostSession::Event::kProbe);
  CHECK(reply.size() == n);  // 1.0x: no amplification
  // A replay of the same probe gets nothing at all.
  std::vector<uint8_t> again;
  CHECK(host.Receive(buf, n, shs_test::ClientEndpoint(), 1, &again) == HostSession::Event::kDropped);
  CHECK(again.empty());
  CHECK(!host.SubmitFrame(fi, p.data(), p.size(), 0));
  CHECK(client.Receive(reply.data(), reply.size(), 0) == ClientSession::Event::kProbeAck);
  const auto ack = *client.probeAck();
  // A wrong token or nonce does not validate.
  CHECK(!host.Activate(ack.probeNonce, ack.pathToken ^ 1));
  CHECK(!host.Activate(ack.probeNonce + 1, ack.pathToken));
  CHECK(!host.pathValidated());
  CHECK(host.Activate(ack.probeNonce, ack.pathToken));
  CHECK(host.peer() == shs_test::ClientEndpoint());
  CHECK(host.SubmitFrame(fi, p.data(), p.size(), 0));
  CHECK(host.Poll(0, buf) > 0);
  // After Close nothing leaves and keys are gone.
  host.Close();
  CHECK(host.Poll(10'000, buf) == 0);
  CHECK(!host.SubmitFrame(fi, p.data(), p.size(), 10'000));
}

}  // namespace
