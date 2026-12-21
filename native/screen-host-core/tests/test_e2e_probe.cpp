// screen_e2e_probe against a mock engine C host on a loopback port.
#include <cstdio>
#include <sstream>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "check.h"
#include "e2e_probe.h"
#include "mock_host.h"
#include "probe_net.h"
#include "screen_host/protocol.h"

namespace {

namespace p = shs::proto;
namespace pr = shs::probe;

template <typename T>
std::vector<T> Of(const std::vector<p::ClientMessage>& msgs) {
  std::vector<T> out;
  for (const auto& m : msgs) {
    if (const T* v = std::get_if<T>(&m)) out.push_back(*v);
  }
  return out;
}

pr::Options OptionsFor(const shs_test::MockHost& host, double seconds) {
  pr::Options o;
  o.port = host.port();
  o.token = "mock-token";
  o.seconds = seconds;
  return o;
}

bool Contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

}  // namespace

TEST(ProbeHostReaderSplitsMessagesFedByteByByte) {
  p::Bytes stream = p::Welcome(640, 360, shs::Codec::kHevc);
  const p::Bytes pong = p::Pong(42);
  stream.insert(stream.end(), pong.begin(), pong.end());
  pr::HostReader reader;
  std::vector<pr::HostMessage> got;
  for (uint8_t b : stream) CHECK(reader.Feed(&b, 1, &got));
  CHECK(got.size() == 2);
  if (got.size() == 2) {
    CHECK(got[0].type == 0x80 && got[0].payload.size() == 7);
    CHECK(got[1].type == 0x81 && got[1].payload.size() == 8);
  }
  // Longer than the protocol allows: the reader gives up.
  const uint8_t huge[] = {0x83, 0x7F, 0xFF, 0xFF, 0xFF};
  pr::HostReader bad;
  std::vector<pr::HostMessage> none;
  CHECK(!bad.Feed(huge, sizeof huge, &none));
  CHECK(none.empty());
}

TEST(ProbeMeasuresFramesLatencyAndPongs) {
  shs_test::MockHost host({});
  CHECK(host.Start());
  pr::Options o = OptionsFor(host, 1.0);
  o.pingMs = 200;
  o.maxFps = 60;
  o.preset = 1;
  o.maxWidth = 1280;
  o.maxHeight = 720;
  const pr::Result r = pr::Run(o);
  host.Join();

  CHECK(r.ok);
  CHECK(r.step.empty());
  CHECK(r.port == o.port && o.port > 0);
  CHECK(r.acceptedMs >= 0);
  CHECK(r.welcomeMs >= r.acceptedMs);
  CHECK(r.firstFrameMs >= r.welcomeMs);
  CHECK(r.width == 640 && r.height == 360 && r.codec == 1);
  // 10 ms frames for about a second (loaded machines run slower).
  CHECK(r.frames >= 30 && r.frames <= host.framesSent);
  CHECK(r.keyframes >= 1);
  CHECK(r.fps > 25 && r.fps < 200);
  CHECK(r.videoBytes == static_cast<uint64_t>(r.frames) * 1004);
  CHECK(r.mbps > 0.1);
  // Stamped 5 ms before sending, same clock.
  CHECK(r.clock == "shared");
  CHECK(r.captureToArrived.count == r.frames);
  CHECK(r.captureToArrived.p50 >= 4.9 && r.captureToArrived.p50 < 200);
  CHECK(r.captureToArrived.p95 >= r.captureToArrived.p50);
  CHECK(r.captureToArrived.max >= r.captureToArrived.p95);
  CHECK(r.frameGaps.count == r.frames - 1);
  CHECK(r.frameGaps.p50 > 1 && r.frameGaps.p50 < 100);
  CHECK(r.pings >= 4);
  CHECK(r.pong.count >= 3);
  CHECK(r.pong.p50 >= 0 && r.pong.max < 1000);
  CHECK(r.targetMbps == 6.0);
  CHECK(r.haveTiming && r.captureToEncodedUs == 3000);
  CHECK(r.types.count(0x83) == 1 && r.types.at(0x83) == r.frames);

  const auto hellos = Of<p::Hello>(host.received);
  CHECK(hellos.size() == 1);
  if (!hellos.empty()) CHECK(hellos[0] == (p::Hello{1, "mock-token", 1280, 720}));
  const auto settings = Of<p::Settings>(host.received);
  CHECK(settings.size() == 1);
  if (!settings.empty()) CHECK(settings[0] == (p::Settings{1, 0, 60, 1280, 720}));
  CHECK(static_cast<int>(Of<p::Ping>(host.received).size()) == r.pings);
  // Hello comes first.
  CHECK(!host.received.empty() && std::holds_alternative<p::Hello>(host.received.front()));
}

TEST(ProbeSendsNoSettingsWhenNoneAsked) {
  shs_test::MockHost host({});
  CHECK(host.Start());
  const pr::Result r = pr::Run(OptionsFor(host, 0.3));
  host.Join();
  CHECK(r.ok);
  CHECK(Of<p::Settings>(host.received).empty());
}

TEST(ProbeRegionPointerClipboardAndKeyframe) {
  shs_test::MockHost host({});
  CHECK(host.Start());
  pr::Options o = OptionsFor(host, 1.0);
  o.regions = {{0.3, 100, 50, 200, 100}, {0.6, 0, 0, 0, 0}};
  o.pointerAt = 0.1;
  o.clipboardAt = 0.2;
  o.clipboardText = "probe-nonce";
  o.keyframeAt = 0.45;
  const pr::Result r = pr::Run(o);
  host.Join();

  CHECK(r.ok);
  CHECK(r.regions.size() == 2);
  if (r.regions.size() == 2) {
    const pr::RegionResult& a = r.regions[0];
    CHECK(a.askedMs >= 300);
    CHECK(a.told[0] == 100 && a.told[1] == 50 && a.told[2] == 200 && a.told[3] == 100);
    CHECK(a.regionMs >= 0 && a.regionMs < 500);
    CHECK(a.keyframeMs >= a.regionMs);
    const pr::RegionResult& b = r.regions[1];
    CHECK(b.askedMs >= 600);
    CHECK(b.told[0] == 0 && b.told[1] == 0 && b.told[2] == 0 && b.told[3] == 0);
    CHECK(b.keyframeMs >= b.regionMs && b.regionMs >= 0);
  }
  const auto regions = Of<p::RegionRequest>(host.received);
  CHECK(regions.size() == 2);
  if (regions.size() == 2) {
    CHECK(regions[0] == (p::RegionRequest{100, 50, 200, 100}));
    CHECK(regions[1] == (p::RegionRequest{0, 0, 0, 0}));
  }

  CHECK(r.pointerSent && r.pointerDone);
  CHECK(r.pointerToCentreMs >= 0 && r.pointerBackMs >= 0);
  CHECK(r.cursorX == 100 && r.cursorY == 80);
  const auto pointers = Of<p::Pointer>(host.received);
  CHECK(pointers.size() == 2);
  if (pointers.size() == 2) {
    CHECK(pointers[0] == (p::Pointer{320, 180, 0}));  // the centre, no buttons
    CHECK(pointers[1] == (p::Pointer{100, 80, 0}));   // back
  }

  CHECK(r.clipboardSent);
  CHECK(r.hostClipboards == 1);
  const auto clips = Of<p::Clipboard>(host.received);
  CHECK(clips.size() == 1 && clips[0].text == "probe-nonce");

  CHECK(Of<p::KeyframeRequest>(host.received).size() == 1);
  CHECK(r.requestedKeyframeMs >= 0 && r.requestedKeyframeMs < 500);
  // The first frame, the requested one and one per region.
  CHECK(r.keyframes >= 4);
}

TEST(ProbePauseStopsVideoAndResumeBringsAKeyframe) {
  shs_test::MockHost host({});
  CHECK(host.Start());
  pr::Options o = OptionsFor(host, 1.0);
  o.pauseAt = 0.3;
  o.pauseFor = 0.4;
  o.pingMs = 100;
  const pr::Result r = pr::Run(o);
  host.Join();

  CHECK(r.ok);
  CHECK(r.paused);
  CHECK(r.bytesWhilePaused == 0);
  CHECK(r.resumeKeyframeMs >= 0 && r.resumeKeyframeMs < 300);
  CHECK(r.gapsOver100Ms >= 1);  // the pause itself
  CHECK(Of<p::Pause>(host.received).size() == 1);
  CHECK(Of<p::Resume>(host.received).size() == 1);
  // No pings while paused: Pause, then Resume, with no Ping between.
  bool inPause = false, pingInPause = false;
  for (const auto& m : host.received) {
    if (std::holds_alternative<p::Pause>(m)) inPause = true;
    if (std::holds_alternative<p::Resume>(m)) inPause = false;
    if (inPause && std::holds_alternative<p::Ping>(m)) pingInPause = true;
  }
  CHECK(!pingInPause);
}

TEST(ProbeReportsRelativeLatencyWhenClocksDiffer) {
  shs_test::MockHostConfig c;
  c.clockSkewMicros = 3'600'000'000LL;  // the host's clock is an hour ahead
  shs_test::MockHost host(c);
  CHECK(host.Start());
  const pr::Result r = pr::Run(OptionsFor(host, 0.5));
  host.Join();
  CHECK(r.ok);
  CHECK(r.clock == "unaligned");
  CHECK(r.captureToArrived.count == r.frames);
  CHECK(r.captureToArrived.p50 >= 0 && r.captureToArrived.p50 < 200);
}

TEST(ProbeWrongTokenGetsBye) {
  shs_test::MockHost host({});
  CHECK(host.Start());
  pr::Options o = OptionsFor(host, 1.0);
  o.token = "wrong";
  const pr::Result r = pr::Run(o);
  host.Join();
  CHECK(!r.ok);
  CHECK(r.step == "bye");
  CHECK(r.bye == 1);
  CHECK(r.byeDetail == "unknown token");
  CHECK(r.frames == 0);
  CHECK(r.clock == "none");
}

TEST(ProbeConnectFailsWhenNothingListens) {
  int port = 0;
  {
    shs::net::Listener l;
    CHECK(l.Listen(0));
    port = l.port();
  }
  pr::Options o;
  o.port = port;
  o.token = "t";
  o.seconds = 0.2;
  o.connectTimeoutMs = 500;
  const pr::Result r = pr::Run(o);
  CHECK(!r.ok);
  CHECK(r.step == "connect");
  CHECK(Contains(pr::ToJson(r), "\"step\":\"connect\""));
}

TEST(ProbeJsonEscapesTextAndIsOneLine) {
  pr::Result r;
  r.step = "bye";
  r.bye = 4;
  r.byeDetail = "bad \"frame\"\n\\x\x01";
  const std::string j = pr::ToJson(r);
  CHECK(Contains(j, "\"byeDetail\":\"bad \\\"frame\\\"\\n\\\\x\\u0001\""));
  CHECK(j.find('\n') == std::string::npos);
  CHECK(j.front() == '{' && j.back() == '}');
}

TEST(ProbeMainRunsWithTokenFromStdin) {
  shs_test::MockHost host({});
  CHECK(host.Start());
  const std::string port = std::to_string(host.port());
  const char* argv[] = {"screen_e2e_probe", "--port", port.c_str(), "--token-stdin", "--seconds", "0.6",
                        "--fps", "30", "--max", "800x600", "--region-at", "0.2", "10,20,300,200",
                        "--clipboard-at", "0.1", "hello", "--pointer-at", "0.1"};
  std::istringstream in("mock-token\n");
  std::ostringstream out, err;
  const int code = pr::Main(static_cast<int>(sizeof argv / sizeof *argv), argv, in, out, err);
  host.Join();
  CHECK(code == 0);
  const std::string j = out.str();
  CHECK(j.rfind("{\"ok\":true", 0) == 0);
  CHECK(!j.empty() && j.back() == '\n' && j.find('\n') == j.size() - 1);
  CHECK(Contains(j, "\"asked\":[10,20,300,200]"));
  CHECK(Contains(j, "\"region\":[10,20,300,200]"));
  CHECK(Contains(j, "\"captureToArrivedMs\":{"));
  CHECK(Contains(j, "\"pointer\":{\"sent\":true,\"done\":true"));
  CHECK(!Contains(j, "hello"));  // the clipboard text stays out of the report
  CHECK(!Contains(j, "mock-token"));
  const auto hellos = Of<p::Hello>(host.received);
  CHECK(hellos.size() == 1 && hellos[0].token == "mock-token" && hellos[0].maxWidth == 800);
  const auto settings = Of<p::Settings>(host.received);
  CHECK(settings.size() == 1 && settings[0] == (p::Settings{0, 0, 30, 800, 600}));
}

TEST(ProbeMainExitCodes) {
  {
    const char* argv[] = {"screen_e2e_probe", "--help"};
    std::istringstream in;
    std::ostringstream out, err;
    CHECK(pr::Main(2, argv, in, out, err) == 0);
    CHECK(Contains(out.str(), "usage: screen_e2e_probe"));
  }
  {
    const char* argv[] = {"screen_e2e_probe", "--token-stdin"};  // no port
    std::istringstream in("t\n");
    std::ostringstream out, err;
    CHECK(pr::Main(2, argv, in, out, err) == 2);
    CHECK(Contains(out.str(), "\"step\":\"usage\""));
  }
  {
    const char* argv[] = {"screen_e2e_probe", "--port", "47310"};  // no token
    std::istringstream in;
    std::ostringstream out, err;
    CHECK(pr::Main(3, argv, in, out, err) == 2);
  }
  {
    const char* argv[] = {"screen_e2e_probe", "--port", "47310", "--token-stdin", "--region-at", "1", "nope"};
    std::istringstream in("t\n");
    std::ostringstream out, err;
    CHECK(pr::Main(7, argv, in, out, err) == 2);
  }
  {
    const char* argv[] = {"screen_e2e_probe", "--port", "47310", "--token-stdin", "--bogus"};
    std::istringstream in("t\n");
    std::ostringstream out, err;
    CHECK(pr::Main(5, argv, in, out, err) == 2);
  }
  {
    shs_test::MockHost host({});
    CHECK(host.Start());
    const std::string port = std::to_string(host.port());
    const char* argv[] = {"screen_e2e_probe", "--port", port.c_str(), "--token-stdin", "--seconds", "0.5"};
    std::istringstream in("not-the-token\n");
    std::ostringstream out, err;
    CHECK(pr::Main(6, argv, in, out, err) == 1);
    host.Join();
    CHECK(Contains(out.str(), "\"bye\":1"));
  }
}
