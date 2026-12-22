// L1-6 test_delay_gradient_ssh_coexistence: a 3.0 Mbps bottleneck (drop-tail,
// 1 s of buffer) with 60 ms base RTT, shared by UDP video that would like
// 6 Mbps and SSH Ping/Pong. The real host and client sessions run the
// delay-gradient controller from MEDIA_FEEDBACK. Required over the steady
// part (10..60 s):
//   queueing delay q_hat <= 35 ms, SSH RTT inflation p95 <= +25 ms,
//   total wire rate (video + FEC) within [2.3, 2.95] Mbps,
// and 600 ms without feedback asks for fallback to SSH.
#include <algorithm>
#include <cstdio>
#include <deque>
#include <utility>
#include <vector>

#include "check.h"
#include "screen_host/udp_rate.h"
#include "screen_host/udp_session.h"
#include "udp_sim.h"

namespace {

using namespace shs::udp;
using shs_test::Bytes;

double P95(std::vector<double> v) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  return v[static_cast<size_t>(0.95 * static_cast<double>(v.size() - 1))];
}

struct Packet {
  int64_t at = 0;
  Bytes bytes;
  bool pong = false;
  int64_t pingSentUs = 0;
};

Packet MakePacket(int64_t at, Bytes bytes) {
  Packet p;
  p.at = at;
  p.bytes = std::move(bytes);
  return p;
}

// One FIFO link: serialization at `bps`, a buffer of `bufferUs` of queueing,
// then `delayUs` of propagation.
class Bottleneck {
 public:
  Bottleneck(double bps, int64_t delayUs, int64_t bufferUs) : bps_(bps), delayUs_(delayUs), bufferUs_(bufferUs) {}
  // Returns the queueing delay, or -1 when dropped.
  int64_t Send(int64_t now, Packet p) {
    const int64_t start = std::max(now, freeAt_);
    const int64_t wait = start - now;
    if (wait > bufferUs_) return -1;
    const int64_t tx = static_cast<int64_t>(static_cast<double>((p.bytes.size() + 28) * 8) / bps_ * 1e6);
    freeAt_ = start + tx;
    p.at = freeAt_ + delayUs_;
    out_.push_back(std::move(p));
    return wait;
  }
  bool Ready(int64_t now) const { return !out_.empty() && out_.front().at <= now; }
  Packet Take() {
    Packet p = std::move(out_.front());
    out_.pop_front();
    return p;
  }
  int64_t QueueDelay(int64_t now) const { return std::max<int64_t>(0, freeAt_ - now); }

 private:
  double bps_;
  int64_t delayUs_, bufferUs_;
  int64_t freeAt_ = 0;
  std::deque<Packet> out_;
};

struct CoexistResult {
  double qHatMaxMs = 0, qHatP95Ms = 0;
  double queueP95Ms = 0, queueMaxMs = 0;
  double sshP95Ms = 0, sshInflationP95Ms = 0;
  double wireMbps = 0;
  double encoderMbps = 0;
  int64_t clampAfterUs = -1, fallbackAfterUs = -1;
  int64_t minBps = 0;
  uint64_t decreases = 0;
  int framesDecoded = 0;
};

CoexistResult RunCoexist(UdpRateConfig rc, int64_t seconds) {
  constexpr int64_t kStepUs = 250;
  constexpr int64_t kFrameUs = 1'000'000 / 30;
  constexpr int64_t kOneWayUs = 30'000;  // 60 ms base RTT
  constexpr double kDemandBps = 6'000'000;
  constexpr int64_t kClientOffset = -987'654'321;
  const Bytes master = shs_test::MasterSecret();
  HostSession host(master.data(), 0x6060, rc);
  ClientSession client(master.data(), 0x6060);
  CoexistResult r;
  const int64_t t0 = 5'000'000'000LL;
  if (!shs_test::Handshake(host, client, t0, t0 + kClientOffset)) return r;
  Bottleneck down(3'000'000, kOneWayUs, 1'000'000);
  std::deque<Packet> up;
  uint8_t buf[kMaxDatagram];
  uint32_t frameSeq = 0;
  int64_t nextFrame = t0, nextFeedback = t0, nextPing = t0;
  int sshRttMs = 0;
  int64_t lastFeedbackAt = t0;
  const int64_t steadyFrom = t0 + 10'000'000;
  const int64_t end = t0 + seconds * 1'000'000;
  std::vector<double> qHat, queue, ssh;
  uint64_t steadyWireBytes = 0;
  double encoderSum = 0;
  int encoderSamples = 0;
  for (int64_t now = t0; now < end; now += kStepUs) {
    const bool steady = now >= steadyFrom;
    if (now >= nextFrame) {
      const double bps = std::min(kDemandBps, static_cast<double>(host.rate().encoderTargetBps()));
      const size_t size = static_cast<size_t>(bps / 30 / 8);
      const Bytes env = shs_test::FrameBytes(++frameSeq, size);
      FrameInfo fi;
      fi.frameSeq = frameSeq;
      fi.flags = frameSeq == 1 ? kFlagKeyframe : 0;
      host.SubmitFrame(fi, env.data(), env.size(), now);
      nextFrame += kFrameUs;
      if (steady) {
        encoderSum += bps;
        ++encoderSamples;
      }
    }
    if (host.TakeKeyframeRequest(now)) {
      // A real host would send a keyframe next; the size model does not care.
    }
    host.Tick(now);
    for (size_t n; (n = host.Poll(now, buf)) != 0;) {
      if (steady) steadyWireBytes += n;
      const int64_t wait = down.Send(now, MakePacket(0, Bytes(buf, buf + n)));
      if (steady && wait >= 0) queue.push_back(static_cast<double>(wait) / 1000.0);
    }
    const int64_t cnow = now + kClientOffset;
    while (down.Ready(now)) {
      Packet p = down.Take();
      if (p.pong) {
        sshRttMs = static_cast<int>((now - p.pingSentUs) / 1000);
        client.SetRttMs(sshRttMs);
        if (steady) ssh.push_back(static_cast<double>(now - p.pingSentUs) / 1000.0);
        continue;
      }
      client.Receive(p.bytes.data(), p.bytes.size(), cnow);
    }
    r.framesDecoded += static_cast<int>(client.TakeDecodable(cnow).size());
    if (now >= nextPing) {
      // SSH Ping: up the uncongested path, Pong back through the bottleneck.
      Packet ping = MakePacket(now + kOneWayUs, Bytes(64));
      ping.pingSentUs = now;
      up.push_back(ping);
      nextPing += 100'000;
    }
    if (now >= nextFeedback) {
      const size_t n = client.MakeFeedback(cnow, sshRttMs, buf);
      up.push_back(MakePacket(now + kOneWayUs, Bytes(buf, buf + n)));
      nextFeedback += 50'000;
    }
    while (!up.empty() && up.front().at <= now) {
      Packet p = std::move(up.front());
      up.pop_front();
      if (p.pingSentUs) {
        Packet pong = MakePacket(0, Bytes(100));
        pong.pong = true;
        pong.pingSentUs = p.pingSentUs;
        down.Send(now, std::move(pong));
        continue;
      }
      std::vector<uint8_t> reply;
      if (host.Receive(p.bytes.data(), p.bytes.size(), shs_test::ClientEndpoint(), now, &reply) ==
          HostSession::Event::kFeedback)
        lastFeedbackAt = now;
      if (steady) qHat.push_back(host.rate().queueDelayMs());
    }
  }
  r.qHatP95Ms = P95(qHat);
  r.qHatMaxMs = qHat.empty() ? 0 : *std::max_element(qHat.begin(), qHat.end());
  r.queueP95Ms = P95(queue);
  r.queueMaxMs = queue.empty() ? 0 : *std::max_element(queue.begin(), queue.end());
  r.sshP95Ms = P95(ssh);
  r.sshInflationP95Ms = r.sshP95Ms - 2.0 * kOneWayUs / 1000.0;
  r.wireMbps = static_cast<double>(steadyWireBytes) * 8 / (static_cast<double>(end - steadyFrom) / 1e6) / 1e6;
  r.encoderMbps = encoderSamples ? encoderSum / encoderSamples / 1e6 : 0;
  r.decreases = host.rate().decreases();
  // Then the feedback stops (UDP blackholed upstream): time since the last
  // feedback the host received.
  const int64_t silentFrom = lastFeedbackAt;
  for (int64_t now = end; now < end + 1'000'000; now += 250) {
    host.Tick(now);
    if (r.clampAfterUs < 0 && host.rate().totalWireBps() == rc.minBps) r.clampAfterUs = now - silentFrom;
    if (r.fallbackAfterUs < 0 && host.rate().fallbackRequested()) r.fallbackAfterUs = now - silentFrom;
  }
  r.minBps = host.rate().totalWireBps();
  return r;
}

TEST(TestDelayGradientSshCoexistence) {
  UdpRateConfig rc;
  rc.minBps = 500'000;
  rc.maxBps = 12'000'000;
  rc.startBps = 2'000'000;
  const CoexistResult r = RunCoexist(rc, 60);
  std::printf("L1-6 3.0 Mbps bottleneck, 60 ms RTT, 6 Mbps demand: q_hat p95 %.1f ms max %.1f ms, bottleneck "
              "queue p95 %.1f ms max %.1f ms, SSH RTT p95 %.1f ms (+%.1f ms), wire %.3f Mbps (encoder %.3f Mbps), "
              "%llu decreases, %d frames decoded; silence: clamp to min after %lld ms, fallback after %lld ms\n",
              r.qHatP95Ms, r.qHatMaxMs, r.queueP95Ms, r.queueMaxMs, r.sshP95Ms, r.sshInflationP95Ms, r.wireMbps,
              r.encoderMbps, static_cast<unsigned long long>(r.decreases), r.framesDecoded,
              static_cast<long long>(r.clampAfterUs / 1000), static_cast<long long>(r.fallbackAfterUs / 1000));
  CHECK(r.qHatMaxMs <= 35);
  CHECK(r.queueP95Ms <= 35);
  CHECK(r.sshInflationP95Ms <= 25);
  CHECK(r.wireMbps >= 2.3 && r.wireMbps <= 2.95);
  CHECK(r.framesDecoded > 1500);
  CHECK(r.clampAfterUs >= 300'000 && r.clampAfterUs <= 301'000);
  CHECK(r.fallbackAfterUs >= 600'000 && r.fallbackAfterUs <= 601'000);
  CHECK(r.minBps == rc.minBps);
}

// The same link without rate control (the encoder held at 6 Mbps): the
// bottleneck queue bloats past 400 ms.
TEST(TestUncontrolledBaselineBloats) {
  UdpRateConfig rc;
  rc.minBps = rc.maxBps = rc.startBps = 6'500'000;
  const CoexistResult r = RunCoexist(rc, 20);
  std::printf("L1-6 baseline without control: bottleneck queue p95 %.0f ms, SSH RTT p95 %.0f ms\n", r.queueP95Ms,
              r.sshP95Ms);
  CHECK(r.queueP95Ms > 400);
  CHECK(r.sshP95Ms > 400);
}

TEST(TestRateControllerUnits) {
  UdpRateConfig rc;
  rc.minBps = 500'000;
  rc.maxBps = 10'000'000;
  rc.startBps = 4'000'000;
  UdpRateController c(rc);
  // A clock offset of any size and a wrap of the 32-bit sample do not matter.
  int64_t now = 0;
  const uint32_t offset = 0xfffff000u;
  for (int i = 0; i < 40; ++i, now += 50'000) {
    RateFeedback f;
    f.owdUs = static_cast<int32_t>(offset + 30'000u + static_cast<uint32_t>(i * 7));
    f.sshRttMs = 60;
    f.hasAckSeq = false;
    c.OnFeedback(now, f);
  }
  CHECK(c.queueDelayMs() < 1);
  CHECK(c.totalWireBps() > 4'000'000);  // climbed while the queue stayed empty
  const int64_t before = c.totalWireBps();
  // 50 ms of queueing: q_hat passes 25 ms on the fourth report, rising.
  for (int i = 0; i < 4; ++i, now += 50'000) {
    RateFeedback f;
    f.owdUs = static_cast<int32_t>(offset + 30'000u + 50'000u);
    f.sshRttMs = 60;
    f.receivedBps = 3'000'000;
    f.hasAckSeq = false;
    c.OnFeedback(now, f);
  }
  CHECK(c.totalWireBps() < before);
  CHECK(c.decreases() == 1);
  CHECK(c.totalWireBps() == 2'400'000);  // 0.8 x min(rate, received)
  // Still overused 50 ms later: no second decrease within 150 ms.
  RateFeedback again;
  again.owdUs = static_cast<int32_t>(offset + 80'000u);
  again.sshRttMs = 60;
  again.receivedBps = 3'000'000;
  again.hasAckSeq = false;
  c.OnFeedback(now, again);
  CHECK(c.decreases() == 1);
  c.OnFeedback(now + 100'000, again);
  CHECK(c.decreases() == 2);
  // SSH RTT inflation alone is overuse.
  UdpRateController s(rc);
  RateFeedback f;
  f.hasOwd = false;
  f.hasAckSeq = false;
  f.sshRttMs = 60;
  s.OnFeedback(0, f);
  f.sshRttMs = 97;  // > 1.35 x 60 + 15
  s.OnFeedback(50'000, f);
  CHECK(s.decreases() == 1);
  // Loss: FEC tiers, encoder target and the refine boost.
  UdpRateController l(rc);
  CHECK(l.refineBoostAllowed());
  for (int i = 0; i < 100; ++i) {
    RateFeedback g;
    g.hasOwd = false;
    g.hasAckSeq = false;
    g.loss = 0.05;
    l.OnFeedback(i * 50'000, g);
  }
  CHECK(!l.refineBoostAllowed());
  CHECK(l.Fec(false).maxK == 10 && l.Fec(false).m == 4);
  CHECK(l.Fec(true).maxK == 8 && l.Fec(true).m == 4);
  CHECK(l.encoderTargetBps() == static_cast<int64_t>(static_cast<double>(l.totalWireBps()) / 1.4));
  CHECK(l.totalWireBps() == rc.startBps);  // loss alone neither climbs nor falls
  CHECK(ScheduleFec(0.002, false).m == 1 && ScheduleFec(0.002, false).maxK == 16);
  CHECK(ScheduleFec(0.002, true).m == 2 && ScheduleFec(0.002, true).maxK == 16);
  CHECK(ScheduleFec(0.01, false).m == 3 && ScheduleFec(0.01, false).maxK == 15);
  CHECK(ScheduleFec(0.01, true).m == 4 && ScheduleFec(0.01, true).maxK == 12);
  // Too many bytes in flight is overuse.
  UdpRateController a(rc);
  for (uint64_t seq = 1; seq <= 200; ++seq) a.OnSent(0, seq, 1200);
  RateFeedback ff;
  ff.hasOwd = false;
  ff.sshRttMs = 60;
  ff.ackSeq = 10;  // 190 x 1200 B in flight > 1.5 x 4 Mbps / 8 x 60 ms
  a.OnFeedback(10'000, ff);
  CHECK(a.inFlightBytes() == 190 * 1200);
  CHECK(a.decreases() == 1);
  // The loss meter.
  LossMeter m;
  for (uint64_t seq = 1; seq <= 100; ++seq)
    if (seq % 10 != 5) m.OnPacket(seq);
  const double lost = m.Take();
  CHECK(lost > 0.099 && lost < 0.101);
  CHECK(m.Take() == 0);
}

}  // namespace
