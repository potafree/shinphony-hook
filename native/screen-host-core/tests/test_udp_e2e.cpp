// The UDP fast path end to end on loopback: the real shs::Session and UDP
// socket (tools/loopback_host) against screen_e2e_probe --udp, with the
// probe's loss and blackhole injection. Also the socket layer on its own.
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>

#include "check.h"
#include "e2e_probe.h"
#include "loopback_host.h"
#include "screen_host/udp_socket.h"

namespace {

namespace u = shs::udp;

shs::UdpBinding Loopback() { return shs::UdpBinding{"127.0.0.1", 0, 0}; }

shs::probe::Options ProbeFor(const shs::loopback::Host& host, double seconds) {
  shs::probe::Options o;
  o.port = host.port();
  o.token = "loopback-token";
  o.seconds = seconds;
  o.pingMs = 100;
  o.udp = true;
  return o;
}

TEST(UdpSocketSendsAndReceivesOnLoopback) {
  const uint8_t lo[4] = {127, 0, 0, 1};
  u::UdpSocket a, b;
  CHECK(a.Open(lo, 4));
  CHECK(b.Open(lo, 4));
  CHECK(a.port() != 0 && b.port() != 0 && a.port() != b.port());
  u::Endpoint to;
  std::memcpy(to.ip.data(), lo, 4);
  to.ipLen = 4;
  to.port = b.port();
  const uint8_t msg[3] = {1, 2, 3};
  CHECK(a.SendTo(to, msg, 3));
  uint8_t buf[2048];
  u::Endpoint from;
  CHECK(b.Recv(buf, sizeof buf, &from, 1000) == 3);
  CHECK(buf[2] == 3 && from.port == a.port() && from.ipLen == 4 && from.ip[0] == 127);
  CHECK(b.Recv(buf, sizeof buf, &from, 0) == 0);  // nothing waiting: no block
}

TEST(UdpSocketTakesTheFirstFreePortOfARange) {
  const uint8_t lo[4] = {127, 0, 0, 1};
  // Find a free pair of ports first (ephemeral), then bind a range over them.
  u::UdpSocket probe;
  CHECK(probe.Open(lo, 4));
  const uint16_t base = probe.port();
  probe.Close();
  if (base > 65530) return;
  u::UdpSocket first, second;
  CHECK(first.Open(lo, 4, base, static_cast<uint16_t>(base + 4)));
  CHECK(first.port() >= base && first.port() <= base + 4);
  CHECK(second.Open(lo, 4, first.port(), first.port()) == false);  // taken
}

TEST(UdpLinkNeedsAnAddressAndDeliversDatagrams) {
  CHECK(u::OpenUdpLink(shs::UdpBinding{}, [](std::vector<uint8_t>, u::Endpoint) {}) == nullptr);
  std::mutex mu;
  std::vector<std::vector<uint8_t>> got;
  auto link = u::OpenUdpLink(Loopback(), [&](std::vector<uint8_t> d, u::Endpoint) {
    std::lock_guard<std::mutex> lock(mu);
    got.push_back(std::move(d));
  });
  CHECK(link != nullptr);
  if (!link) return;
  const uint8_t lo[4] = {127, 0, 0, 1};
  u::UdpSocket s;
  CHECK(s.Open(lo, 4));
  u::Endpoint to;
  std::memcpy(to.ip.data(), lo, 4);
  to.ipLen = 4;
  to.port = link->port();
  const uint8_t msg[2] = {7, 8};
  s.SendTo(to, msg, 2);
  for (int i = 0; i < 200; ++i) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!got.empty()) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  std::lock_guard<std::mutex> lock(mu);
  CHECK(got.size() == 1 && got[0] == (std::vector<uint8_t>{7, 8}));
}

TEST(SecureRandomGivesDifferentBytes) {
  uint8_t a[32] = {}, b[32] = {};
  CHECK(u::SecureRandom(a, sizeof a));
  CHECK(u::SecureRandom(b, sizeof b));
  CHECK(std::memcmp(a, b, sizeof a) != 0);
}

TEST(UdpE2eUpgradesOnLoopbackWithNoVideoBeforeActivation) {
  shs::loopback::Config c;
  c.udp = Loopback();
  c.seconds = 10;
  shs::loopback::Host host(c);
  CHECK(host.Start());
  const shs::probe::Result r = shs::probe::Run(ProbeFor(host, 2.0));
  host.Stop();
  host.Join();
  CHECK(r.ok);
  CHECK(r.udp.offered && r.udp.active && r.udp.activeAtEnd);
  CHECK(r.udp.upgradeMs >= 0 && r.udp.upgradeMs < 250);
  CHECK(r.udp.framesUdp > 30);  // ~60 at 30 fps; CI timers are coarse (48 seen on Windows)
  CHECK(r.udp.framesTcp >= 1);  // the first frame(s) over SSH before the switch
  CHECK(r.udp.videoBeforeActivate == 0);
  CHECK(r.udp.duplicates == 0 && r.udp.seqGaps == 0);
  CHECK(r.udp.fallbacks == 0);
  const auto& rep = host.report();
  CHECK(rep.served && rep.udp.activations == 1);
  CHECK(rep.videoDatagramsBeforeActivate == 0);
  CHECK(rep.probeAcksSent >= 1 && rep.probeAcksSent <= 3);
  std::fprintf(stderr, "udp e2e: upgradeMs=%.1f framesUdp=%d framesTcp=%d\n", r.udp.upgradeMs, r.udp.framesUdp,
               r.udp.framesTcp);
}

TEST(UdpE2eFecAndNacksCarryFivePercentLoss) {
  shs::loopback::Config c;
  c.udp = Loopback();
  shs::loopback::Host host(c);
  CHECK(host.Start());
  shs::probe::Options o = ProbeFor(host, 3.0);
  o.udpLossPercent = 5;
  o.udpSeed = 7;
  const shs::probe::Result r = shs::probe::Run(o);
  host.Stop();
  host.Join();
  CHECK(r.ok && r.udp.active);
  CHECK(r.udp.datagramsDropped > 0);
  CHECK(r.udp.fecRecovered > 0 || r.udp.nacksSent > 0);
  CHECK(r.udp.framesUdp > 45);  // the probe asks for 30 fps: about 90 in 3 s, fewer on CI
  CHECK(r.udp.seqGaps == 0 || r.keyframes > 1);  // a gap only past a recovery keyframe
  std::fprintf(stderr, "udp e2e 5%%: framesUdp=%d fecRecovered=%llu nacks=%llu dropped=%llu lost=%llu\n",
               r.udp.framesUdp, static_cast<unsigned long long>(r.udp.fecRecovered),
               static_cast<unsigned long long>(r.udp.nacksSent),
               static_cast<unsigned long long>(r.udp.datagramsDropped),
               static_cast<unsigned long long>(r.udp.lostFrames));
}

TEST(UdpE2eBlackholeFallsBackToSshWithin650Ms) {
  shs::loopback::Config c;
  c.udp = Loopback();
  shs::loopback::Host host(c);
  CHECK(host.Start());
  shs::probe::Options o = ProbeFor(host, 3.0);
  o.udpDropAt = 1.0;
  const shs::probe::Result r = shs::probe::Run(o);
  host.Stop();
  host.Join();
  CHECK(r.ok);  // no disconnect
  CHECK(r.udp.active && !r.udp.activeAtEnd);
  CHECK(r.udp.fallbacks >= 1);
  CHECK(r.udp.fallbackMs > 0 && r.udp.fallbackMs <= 650);
  CHECK(r.udp.framesTcp > 20);  // video kept coming over SSH (~60 nominal)
  CHECK(host.report().udp.fallbacks == 1);
  std::fprintf(stderr, "udp e2e blackhole: fallbackMs=%.1f framesTcp=%d\n", r.udp.fallbackMs, r.udp.framesTcp);
}

TEST(UdpE2eNoBindingMeansNoOfferAndPlainFrames) {
  shs::loopback::Config c;  // the ticket had no bindIp (loopback tunnel, or an old CLI)
  shs::loopback::Host host(c);
  CHECK(host.Start());
  const shs::probe::Result r = shs::probe::Run(ProbeFor(host, 1.0));
  host.Stop();
  host.Join();
  CHECK(r.ok && r.frames > 10);
  CHECK(!r.udp.offered && !r.udp.active && r.udp.framesUdp == 0);
  CHECK(r.types.count(0x90) == 0);
  CHECK(host.report().udp.offers == 0);
}

TEST(UdpE2eProbeWithoutUdpStaysOnSsh) {
  // A 1.3.1 client: it skips UdpOffer and never answers it. Frames stay in
  // the old format and on SSH.
  shs::loopback::Config c;
  c.udp = Loopback();
  shs::loopback::Host host(c);
  CHECK(host.Start());
  shs::probe::Options o = ProbeFor(host, 1.0);
  o.udp = false;
  const shs::probe::Result r = shs::probe::Run(o);
  host.Stop();
  host.Join();
  CHECK(r.ok && r.frames > 10);
  CHECK(r.types.count(0x90) == 1);
  CHECK(!host.report().udp.frameSeq && host.report().udp.framesUdp == 0);
}

TEST(ProbeUdpJsonReportsTheFastPath) {
  shs::probe::Result r;
  r.udpAsked = true;
  r.udp.offered = r.udp.active = true;
  r.udp.upgradeMs = 12.5;
  r.udp.framesUdp = 100;
  r.udp.framesTcp = 2;
  r.udp.fecRecovered = 3;
  r.udp.nacksSent = 4;
  r.udp.fallbacks = 1;
  const std::string j = shs::probe::ToJson(r);
  for (const char* k : {"\"udp\":{", "\"offered\":true", "\"active\":true", "\"upgradeMs\":12.5",
                        "\"framesUdp\":100", "\"framesTcp\":2", "\"fecRecovered\":3", "\"nacksSent\":4",
                        "\"fallbacks\":1", "\"fallbackMs\":", "\"videoBeforeActivate\":0"}) {
    if (j.find(k) == std::string::npos) std::fprintf(stderr, "missing %s in %s\n", k, j.c_str());
    CHECK(j.find(k) != std::string::npos);
  }
  // Without --udp there is no udp object.
  CHECK(shs::probe::ToJson(shs::probe::Result{}).find("\"udp\"") == std::string::npos);
}

TEST(ProbeUdpCommandLine) {
  std::istringstream in("tok\n");
  std::ostringstream out, err;
  const char* bad[] = {"screen_e2e_probe", "--port", "1", "--token-stdin", "--udp-loss", "101"};
  CHECK(shs::probe::Main(6, bad, in, out, err) == 2);
  std::istringstream in2("tok\n");
  const char* bad2[] = {"screen_e2e_probe", "--port", "1", "--token-stdin", "--udp-drop-at", "x"};
  CHECK(shs::probe::Main(6, bad2, in2, out, err) == 2);
  std::ostringstream help;
  const char* h[] = {"screen_e2e_probe", "--help"};
  CHECK(shs::probe::Main(2, h, in, help, err) == 0);
  CHECK(help.str().find("--udp-drop-at") != std::string::npos);
  CHECK(help.str().find("--udp-loss") != std::string::npos);
}

}  // namespace
