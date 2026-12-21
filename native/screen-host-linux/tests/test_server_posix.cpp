// ScreenServer over real loopback sockets with a fake pipeline, on ports
// 47380-47389 so a running host on 47310-47319 is never touched.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "screen_host/clock.h"
#include "screen_host/protocol.h"
#include "screen_host/server_posix.h"
#include "test_util.h"

namespace {

namespace p = shs::proto;
using shs_test::Bytes;
using shs_test::Closed;
using shs_test::Connect;
using shs_test::ReadMessages;
using shs_test::SendAll;

const std::string kToken(64, 'b');

struct NullVideo : shs::VideoPipeline {
  shs::PipelineEvents events;
  shs::VideoStart Start(int, int, int64_t, int) override {
    shs::VideoStart s;
    s.ok = true;
    s.width = 640;
    s.height = 360;
    s.codec = shs::Codec::kH264;
    // A frame right away, as a real pipeline would.
    shs::EncodedUnit u;
    u.captureMicros = 1;
    u.encodedMicros = 2;
    u.keyframe = true;
    u.parameterSets = {{0x67, 1}, {0x68, 2}};
    u.sample = {0, 0, 0, 1, 0x65};
    if (events.frame) std::thread([f = events.frame, u] { f(u); }).detach();
    return s;
  }
  void Stop() override {}
  void RequestKeyframe() override {}
  void SetRate(int64_t, int) override {}
  void Refine() override {}
};

struct NullInput : shs::InputSink {
  void Pointer(int, int, uint8_t) override {}
  void Scroll(int, int, int, int) override {}
  void Key(uint32_t, bool) override {}
  void Text(const std::string&) override {}
  void Clipboard(const std::string&) override {}
  void ReleaseAll() override {}
};

shs::ScreenServer::Config TestConfig() {
  shs::ScreenServer::Config c;
  c.firstPort = 47380;
  c.lastPort = 47389;
  c.helloTimeoutMs = 300;
  return c;
}

struct Server {
  shs::TokenGate gate;
  shs::ScreenServer server;
  Server()
      : server(TestConfig(), &gate,
               [](const shs::PipelineEvents& ev) {
                 auto v = std::make_unique<NullVideo>();
                 v->events = ev;
                 return shs::SessionDeps{std::move(v), std::make_unique<NullInput>()};
               },
               [] { return shs::DesktopState::kActive; }) {}
};

TEST(ServerListensOnLoopbackOnly) {
  Server srv;
  CHECK(srv.server.Start());
  CHECK(srv.server.port() >= 47380 && srv.server.port() <= 47389);
  // Bound to 127.0.0.1.
  sockaddr_in a{};
  socklen_t len = sizeof a;
  const int c = Connect(srv.server.port());
  CHECK(c >= 0);
  CHECK(getpeername(c, reinterpret_cast<sockaddr*>(&a), &len) == 0);
  CHECK(a.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
  close(c);
  srv.server.Stop();
  CHECK(srv.server.port() == 0);
}

TEST(ServerWrongTokenGetsByeAuth) {
  Server srv;
  CHECK(srv.server.Start());
  const int s = Connect(srv.server.port());
  SendAll(s, p::EncodeClient(p::Hello{1, std::string(64, 'c'), 0, 0}));
  auto m = ReadMessages(s, 1);
  CHECK(m.size() == 1 && m[0].first == 0x8F && m[0].second[0] == 1);
  CHECK(Closed(s));
  close(s);
  srv.server.Stop();
}

TEST(ServerNoHelloInTimeGetsByeAuth) {
  Server srv;
  CHECK(srv.server.Start());
  int s = Connect(srv.server.port());
  auto m = ReadMessages(s, 1);
  CHECK(m.size() == 1 && m[0].first == 0x8F && m[0].second[0] == 1);
  close(s);
  // A first message that is not Hello: same.
  s = Connect(srv.server.port());
  SendAll(s, p::EncodeClient(p::Ping{1}));
  m = ReadMessages(s, 1);
  CHECK(m.size() == 1 && m[0].first == 0x8F && m[0].second[0] == 1);
  close(s);
  srv.server.Stop();
}

TEST(ServerOversizedPreAuthMessageIsAProtocolError) {
  Server srv;
  CHECK(srv.server.Start());
  const int s = Connect(srv.server.port());
  SendAll(s, Bytes{0x13, 0, 0, 0x10, 0x01});
  auto m = ReadMessages(s, 1);
  CHECK(m.size() == 1 && m[0].first == 0x8F && m[0].second[0] == 4);
  close(s);
  srv.server.Stop();
}

TEST(ServerWrongVersionIsAProtocolError) {
  Server srv;
  CHECK(srv.server.Start());
  srv.gate.Arm(kToken, "00000000000000e1", shs::NowMicros());
  const int s = Connect(srv.server.port());
  SendAll(s, p::EncodeClient(p::Hello{2, kToken, 0, 0}));
  auto m = ReadMessages(s, 1);
  CHECK(m.size() == 1 && m[0].first == 0x8F && m[0].second[0] == 4);
  close(s);
  srv.server.Stop();
}

TEST(ServerArmedTokenOpensASessionOnce) {
  Server srv;
  CHECK(srv.server.Start());
  srv.gate.Arm(kToken, "00000000000000f1", shs::NowMicros());
  const int s = Connect(srv.server.port());
  SendAll(s, p::EncodeClient(p::Hello{1, kToken, 0, 0}));
  auto m = ReadMessages(s, 5);  // Accepted, Welcome, Stats, VideoFormat, VideoFrame
  CHECK(m.size() == 5);
  if (m.size() == 5) {
    CHECK(m[0].first == 0x86);
    CHECK(m[1].first == 0x80 && m[1].second == (Bytes{0, 1, 0x02, 0x80, 0x01, 0x68, 2}));
    CHECK(m[2].first == 0x85);
    CHECK(m[3].first == 0x82);
    CHECK(m[4].first == 0x83);
  }
  CHECK(srv.server.sessionActive());
  int nodelay = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof nodelay);
  // A Pong comes back promptly (no waiting for the session's tick).
  for (int i = 0; i < 5; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    SendAll(s, p::EncodeClient(p::Ping{77}));
    // Stats or frames may come first.
    do m = ReadMessages(s, 1);
    while (m.size() == 1 && m[0].first != 0x81);
    const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(m.size() == 1 && m[0].first == 0x81);
    if (ms >= 10) std::fprintf(stderr, "pong took %.1f ms\n", ms);
    CHECK(ms < 10);
  }

  // A second client with an armed token is busy; the used token is refused.
  srv.gate.Arm(std::string(64, 'd'), "00000000000000f2", shs::NowMicros());
  const int s2 = Connect(srv.server.port());
  SendAll(s2, p::EncodeClient(p::Hello{1, std::string(64, 'd'), 0, 0}));
  m = ReadMessages(s2, 1);
  CHECK(m.size() == 1 && m[0].first == 0x8F && m[0].second[0] == 2);
  close(s2);
  const int s3 = Connect(srv.server.port());
  SendAll(s3, p::EncodeClient(p::Hello{1, kToken, 0, 0}));
  m = ReadMessages(s3, 1);
  CHECK(m.size() == 1 && m[0].first == 0x8F && m[0].second[0] == 1);
  close(s3);

  // The client leaves: the session ends and a new one may start.
  close(s);
  for (int i = 0; i < 50 && srv.server.sessionActive(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(!srv.server.sessionActive());
  srv.gate.Arm(std::string(64, 'e'), "00000000000000f4", shs::NowMicros());
  const int s4 = Connect(srv.server.port());
  SendAll(s4, p::EncodeClient(p::Hello{1, std::string(64, 'e'), 0, 0}));
  m = ReadMessages(s4, 2);
  if (!(m.size() == 2 && m[0].first == 0x86 && m[1].first == 0x80)) {
    for (const auto& [type, body] : m) std::fprintf(stderr, "got 0x%02x (%zu bytes)%s\n", type, body.size(), type == 0x8F && !body.empty() ? (" reason " + std::to_string(body[0])).c_str() : "");
  }
  CHECK(m.size() == 2 && m[0].first == 0x86 && m[1].first == 0x80);
  close(s4);
  srv.server.Stop();
}

TEST(ServerStopSaysHostStopped) {
  Server srv;
  CHECK(srv.server.Start());
  srv.gate.Arm(kToken, "00000000000000f3", shs::NowMicros());
  const int s = Connect(srv.server.port());
  SendAll(s, p::EncodeClient(p::Hello{1, kToken, 0, 0}));
  ReadMessages(s, 5);
  srv.server.Stop();
  auto m = ReadMessages(s, 100);
  bool bye = false;
  for (auto& msg : m) bye |= msg.first == 0x8F && msg.second[0] == 3;
  CHECK(bye);
  CHECK(Closed(s));
  close(s);
}

TEST(ServerTooManyWaitingConnectionsAreBusy) {
  Server srv;
  CHECK(srv.server.Start());
  std::vector<int> waiting;
  for (int i = 0; i < 4; ++i) waiting.push_back(Connect(srv.server.port()));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const int extra = Connect(srv.server.port());
  auto m = ReadMessages(extra, 1);
  CHECK(m.size() == 1 && m[0].first == 0x8F && m[0].second[0] == 2);
  close(extra);
  for (int s : waiting) close(s);
  srv.server.Stop();
}

TEST(ServerSkipsAPortInUse) {
  // Another program listens on the first port.
  const int hold = socket(AF_INET, SOCK_STREAM, 0);
  int on = 1;
  setsockopt(hold, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(47380);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  const bool held = bind(hold, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && listen(hold, 1) == 0;
  CHECK(held);
  Server srv;
  CHECK(srv.server.Start());
  if (held) CHECK(srv.server.port() == 47381);
  srv.server.Stop();
  close(hold);
}

TEST(ServerNoFreePortFails) {
  std::vector<int> holds;
  for (int port = 47380; port <= 47389; ++port) {
    const int h = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (bind(h, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && listen(h, 1) == 0) holds.push_back(h);
    else close(h);
  }
  Server srv;
  if (holds.size() == 10) CHECK(!srv.server.Start());
  for (int h : holds) close(h);
}

}  // namespace
