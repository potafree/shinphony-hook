#include <cstdint>
#include <cstdio>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "check.h"
#include "late_reader.h"
#include "screen_host/input_map.h"
#include "screen_host/session.h"
#include "screen_host/typist.h"

namespace {

namespace p = shs::proto;
using Bytes = std::vector<uint8_t>;

struct Msg {
  uint8_t type;
  Bytes payload;
};

struct FakeVideo : shs::VideoPipeline {
  int starts = 0, stops = 0, keyframes = 0, refines = 0;
  int lastMaxW = -1, lastMaxH = -1;
  int64_t lastBps = 0;
  int lastFps = 0;
  shs::VideoStart Start(int maxW, int maxH, int64_t bps, int fps) override {
    ++starts;
    lastMaxW = maxW;
    lastMaxH = maxH;
    lastBps = bps;
    lastFps = fps;
    shs::VideoStart s;
    s.ok = true;
    s.width = maxW ? maxW : 1920;
    s.height = maxH ? maxH : 1080;
    s.codec = shs::Codec::kHevc;
    s.lowLatency = true;
    return s;
  }
  void Stop() override { ++stops; }
  void RequestKeyframe() override { ++keyframes; }
  void SetRate(int64_t bps, int fps) override {
    lastBps = bps;
    lastFps = fps;
  }
  void Refine() override { ++refines; }
};

struct FakeInput : shs::InputSink {
  std::vector<std::string> calls;
  void Pointer(int x, int y, uint8_t b) override {
    calls.push_back("pointer " + std::to_string(x) + "," + std::to_string(y) + " " + std::to_string(b));
  }
  void Scroll(int, int, int dx, int dy) override {
    calls.push_back("scroll " + std::to_string(dx) + "," + std::to_string(dy));
  }
  void Key(uint32_t k, bool d) override { calls.push_back("key " + std::to_string(k) + (d ? " down" : " up")); }
  // When set, Text types through it (as the Windows injector does).
  shs::Typist* typist = nullptr;
  void Text(const std::string& t) override {
    calls.push_back("text " + t);
    if (typist) typist->Type(t);
  }
  bool TextDone() override { return !typist || typist->Done(); }
  void Clipboard(const std::string& t) override { calls.push_back("clipboard " + t); }
  void ReleaseAll() override {
    calls.push_back("release");
    if (typist) typist->Release();
  }
};

struct Rig {
  FakeVideo video;
  FakeInput input;
  std::vector<Msg> out;
  std::vector<size_t> unsent;  // sizes not yet reported as sent
  bool closed = false;
  std::vector<shs::DesktopState> desktops;
  shs::DesktopState consoleNow = shs::DesktopState::kActive;
  int desktopPolls = 0;
  shs::Session session;

  Rig()
      : session(shs::Session::Ports{
            [this](p::Bytes b) {
              unsent.push_back(b.size());
              out.push_back({b[0], Bytes(b.begin() + 5, b.end())});
            },
            [this] { closed = true; }, &video, &input,
            [this](shs::DesktopState d) { desktops.push_back(d); },
            [this] {
              ++desktopPolls;
              return consoleNow;
            }}) {}

  // The transport sends everything queued.
  void Drain(int64_t now) {
    for (size_t n : unsent) session.OnSent(n, now);
    unsent.clear();
  }
  std::vector<uint8_t> Types() const {
    std::vector<uint8_t> t;
    for (const Msg& m : out) t.push_back(m.type);
    return t;
  }
  size_t Count(uint8_t type) const {
    size_t n = 0;
    for (const Msg& m : out) n += m.type == type;
    return n;
  }
};

p::Hello Hello(uint16_t w = 0, uint16_t h = 0) { return p::Hello{1, std::string(64, 'a'), w, h}; }

shs::EncodedUnit Unit(int64_t capture, bool key, Bytes sps = {}) {
  shs::EncodedUnit u;
  u.captureMicros = capture;
  u.encodedMicros = capture + 5'000;
  u.keyframe = key;
  if (!sps.empty()) u.parameterSets = {sps, {0x44, 1}};
  u.sample = {0, 0, 0, 2, 0x26, 1};
  return u;
}

TEST(SessionBeginSendsWelcomeAndStats) {
  Rig r;
  r.session.Begin(Hello(1280, 720), shs::DesktopState::kActive, 0);
  CHECK(r.video.starts == 1 && r.video.lastMaxW == 1280 && r.video.lastMaxH == 720);
  CHECK(r.video.lastFps == 30);
  CHECK((r.Types() == std::vector<uint8_t>{0x80, 0x85}));
  CHECK(r.out[0].payload == (Bytes{0, 1, 0x05, 0x00, 0x02, 0xD0, 1}));
}

TEST(SessionBeginWhileLockedWaitsForTheDesktop) {
  Rig r;
  r.consoleNow = shs::DesktopState::kLocked;
  r.session.Begin(Hello(1280, 720), shs::DesktopState::kLocked, 0);
  // DesktopState at once; nothing captured, no Welcome yet.
  CHECK((r.Types() == std::vector<uint8_t>{0x8E}));
  CHECK(r.out[0].payload == Bytes{1});
  CHECK(r.video.starts == 0);
  r.session.Tick(300'000);
  CHECK(r.desktopPolls >= 1 && r.out.size() == 1 && r.video.starts == 0);
  // Requests while not active are dropped, Settings are kept for the start.
  r.session.OnMessage(p::KeyframeRequest{}, 310'000);
  r.session.OnMessage(p::Clipboard{"c"}, 320'000);
  r.session.OnMessage(p::Settings{0, 0, 60, 640, 360}, 330'000);
  CHECK(r.video.keyframes == 0 && r.input.calls.empty() && r.video.starts == 0);
  // The user signs in: DesktopState 0, then Welcome with the latest size.
  r.consoleNow = shs::DesktopState::kActive;
  r.session.Tick(700'000);
  CHECK(r.out.size() >= 3);
  if (r.out.size() >= 3) {
    CHECK(r.out[1].type == 0x8E && r.out[1].payload == Bytes{0});
    CHECK(r.out[2].type == 0x80);
  }
  CHECK(r.video.starts == 1 && r.video.lastMaxW == 640 && r.video.lastFps == 60);
}

TEST(SessionLockedAtBeginTimesOut) {
  Rig r;
  r.consoleNow = shs::DesktopState::kSecure;
  r.session.Begin(Hello(), shs::DesktopState::kSecure, 0);
  r.session.Tick(shs::Session::kLockedTimeoutMicros + 1);
  CHECK(r.closed && r.out.back().type == 0x8F);
  CHECK(r.video.stops == 0);  // never started
}

TEST(SessionVideoFormatBeforeFramesAndOnChange) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  r.session.OnFrame(Unit(10, true, {0x42, 1}), 20);
  r.session.OnFrame(Unit(20, false), 30);
  r.session.OnFrame(Unit(30, true, {0x42, 1}), 40);  // same sets: no new VideoFormat
  r.session.OnFrame(Unit(40, true, {0x42, 2}), 50);  // changed
  CHECK((r.Types() == std::vector<uint8_t>{0x82, 0x83, 0x83, 0x83, 0x82, 0x83}));
  // VideoFrame: u64 capture time, u8 flags, sample.
  CHECK(r.out[1].payload == (Bytes{0, 0, 0, 0, 0, 0, 0, 10, 1, 0, 0, 0, 2, 0x26, 1}));
  CHECK(r.out[2].payload[8] == 0);
}

TEST(SessionPingNetworkAndKeyframe) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  r.session.OnMessage(p::Ping{0x0102030405060708ull}, 1);
  CHECK(r.out.size() == 1 && r.out[0].type == 0x81 && r.out[0].payload == (Bytes{1, 2, 3, 4, 5, 6, 7, 8}));
  r.session.OnMessage(p::KeyframeRequest{}, 2);
  CHECK(r.video.keyframes == 1);
  r.session.OnMessage(p::NetworkReport{60}, 3);  // budget becomes 120 ms
}

TEST(SessionInputForwardedOnlyWhileActive) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.session.OnMessage(p::Pointer{10, 20, 1}, 1);
  r.session.OnMessage(p::Scroll{1, 2, 0, -3}, 2);
  r.session.OnMessage(p::Key{0x61, true}, 3);
  r.session.OnMessage(p::Text{"h"}, 4);
  r.session.OnMessage(p::Clipboard{"c"}, 5);
  CHECK((r.input.calls == std::vector<std::string>{"pointer 10,20 1", "scroll 0,-3", "key 97 down", "text h",
                                                   "clipboard c"}));
  r.input.calls.clear();
  r.session.OnDesktop(shs::DesktopState::kSecure, 6);
  CHECK(r.input.calls == std::vector<std::string>{"release"});  // held keys/buttons let go
  r.input.calls.clear();
  r.session.OnMessage(p::Pointer{10, 20, 0}, 7);
  r.session.OnMessage(p::Key{0x61, false}, 8);
  r.session.OnMessage(p::Text{"x"}, 9);
  r.session.OnMessage(p::Clipboard{"y"}, 10);
  CHECK(r.input.calls.empty());
}

std::string Typed(const std::vector<std::string>& calls) {
  std::string t;
  for (const std::string& c : calls) {
    if (c.rfind("text ", 0) == 0) t += c.substr(5);
  }
  return t;
}

TEST(SessionTextBurstTypesOneCharacterPerGap) {
  // A burst typed at once outran the app reading VK_PACKET characters: every
  // character after the first few came out as the last one.
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  constexpr int64_t gap = shs::Session::kTextGapMicros;
  r.session.OnMessage(p::Text{"hello from my phone"}, 1'000);
  CHECK(r.input.calls == std::vector<std::string>{"text h"});
  CHECK(r.session.InputDueMicros() == 1'000 + gap);
  r.session.PumpInput(1'000 + gap - 1);
  CHECK(r.input.calls.size() == 1);
  int64_t t = 1'000;
  for (int i = 0; i < 18; ++i) {
    t += gap;
    r.session.PumpInput(t);
    r.session.PumpInput(t);
  }
  CHECK(r.input.calls.size() == 19);
  CHECK(Typed(r.input.calls) == "hello from my phone");
  CHECK(r.session.InputDueMicros() == -1);
}

TEST(SessionInputAfterTextWaitsBehindIt) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  constexpr int64_t gap = shs::Session::kTextGapMicros;
  r.session.OnMessage(p::Text{"ab"}, 1'000);
  r.session.OnMessage(p::Key{0xff0d, true}, 1'001);
  r.session.OnMessage(p::Pointer{5, 6, 1}, 1'002);
  r.session.OnMessage(p::Text{"c"}, 1'003);
  CHECK(r.input.calls == std::vector<std::string>{"text a"});
  r.session.Tick(1'000 + gap);
  CHECK((r.input.calls == std::vector<std::string>{"text a", "text b", "key 65293 down", "pointer 5,6 1"}));
  r.session.PumpInput(1'000 + 2 * gap);
  CHECK(r.input.calls.back() == "text c");
  r.input.calls.clear();
  r.session.OnMessage(p::Text{"d"}, 1'000 + 2 * gap + 1);  // too soon after "c"
  CHECK(r.input.calls.empty());
  r.session.PumpInput(1'000 + 3 * gap);
  CHECK(r.input.calls == std::vector<std::string>{"text d"});
}

TEST(SessionPendingTextDroppedOnPauseLockAndClose) {
  {
    Rig r;
    r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
    r.session.OnMessage(p::Text{"abc"}, 1'000);
    r.session.OnMessage(p::Pause{}, 1'001);
    r.session.OnMessage(p::Resume{}, 1'002);
    r.session.PumpInput(1'000'000);
    CHECK(Typed(r.input.calls) == "a");
    CHECK(r.session.InputDueMicros() == -1);
  }
  {
    Rig r;
    r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
    r.session.OnMessage(p::Text{"abc"}, 1'000);
    r.session.OnDesktop(shs::DesktopState::kLocked, 1'001);
    r.session.OnDesktop(shs::DesktopState::kActive, 1'002);
    r.session.PumpInput(1'000'000);
    CHECK(Typed(r.input.calls) == "a");
  }
  {
    Rig r;
    r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
    r.session.OnMessage(p::Text{"abc"}, 1'000);
    r.session.Close();
    r.session.PumpInput(1'000'000);
    CHECK(Typed(r.input.calls) == "a");
    CHECK(r.session.InputDueMicros() == -1);
  }
}

TEST(SessionPendingTextIsCapped) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  const size_t cap = shs::Session::kMaxPendingText;
  r.session.OnMessage(p::Text{std::string(cap + 50, 'x')}, 1'000);
  for (size_t i = 0; i < cap + 100; ++i) r.session.PumpInput(1'000 + static_cast<int64_t>(i + 1) * shs::Session::kTextGapMicros);
  CHECK(Typed(r.input.calls).size() == cap);
}

// The strand: wakes when the session's input is due (1 ms steps); the app
// reads its queue when readsAt says so. Returns when nothing waits.
int64_t RunStrand(Rig& r, shs_test::LateReader& app, int64_t& clock, int64_t from, int64_t until,
                  const std::function<bool(int64_t)>& readsAt) {
  for (int64_t t = from; t <= until; t += 1'000) {
    clock = t;
    if (readsAt(t)) app.Read();
    const int64_t due = r.session.InputDueMicros();
    if (due >= 0 && due <= t) r.session.PumpInput(t);
    if (r.session.InputDueMicros() < 0 && app.queue.empty()) return t;
  }
  return -1;
}

TEST(SessionLateReaderTypedAtAFixedGapGetsTheFieldResult) {
  // Tier B 2026-12-06: " tierb ok" from the phone arrived in Notepad as
  // " bbbbb kk". Without a probe the typist types each character at the
  // session's 8 ms gap; an app that reads at 4, 44, 50 and 84 ms gets exactly
  // the field result.
  Rig r;
  shs_test::LateReader app;
  int64_t clock = 0;
  shs::Typist typist(app.Ports(&clock, /*probe=*/false));
  r.input.typist = &typist;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  constexpr int64_t t0 = 1'000'000;
  clock = t0;
  r.session.OnMessage(p::Text{" tierb ok"}, t0);
  const std::set<int64_t> reads{t0 + 4'000, t0 + 44'000, t0 + 50'000, t0 + 84'000};
  RunStrand(r, app, clock, t0, t0 + 200'000, [&](int64_t t) { return reads.count(t) > 0; });
  CHECK(app.typed == u" bbbbb kk");
}

TEST(SessionTextWaitsUntilTheAppReadEachKey) {
  // The same app, reading only every 40 ms: each key waits until it was read.
  Rig r;
  shs_test::LateReader app;
  int64_t clock = 0;
  shs::Typist typist(app.Ports(&clock));
  r.input.typist = &typist;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  constexpr int64_t t0 = 1'000'000;
  clock = t0;
  r.session.OnMessage(p::Text{" tierb ok"}, t0);
  r.session.OnMessage(p::Key{0xff0d, true}, t0 + 1);  // Return after the text
  const int64_t end = RunStrand(r, app, clock, t0, t0 + 5'000'000, [&](int64_t t) { return (t - t0) % 40'000 == 4'000; });
  CHECK(end > 0);
  CHECK(app.typed == u" tierb ok");
  CHECK(r.input.calls.back() == "key 65293 down");
  CHECK(typist.timeouts() == 0);
}

TEST(SessionInputAfterTextWaitsUntilTheAppReadIt) {
  Rig r;
  shs_test::LateReader app;
  int64_t clock = 0;
  shs::Typist typist(app.Ports(&clock));
  r.input.typist = &typist;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  constexpr int64_t gap = shs::Session::kTextGapMicros;
  clock = 1'000;
  r.session.OnMessage(p::Text{"a"}, 1'000);
  r.session.OnMessage(p::Key{0xff0d, true}, 1'001);
  CHECK(r.session.InputDueMicros() >= 0);  // the strand keeps polling
  clock = 1'000 + 3 * gap;
  r.session.PumpInput(clock);
  CHECK(r.input.calls.back() == "text a");  // not read yet
  app.Read();
  r.session.PumpInput(clock);  // a up
  CHECK(r.input.calls.back() == "text a");
  app.Read();
  r.session.PumpInput(clock);
  CHECK(r.input.calls.back() == "key 65293 down");
  CHECK(r.session.InputDueMicros() == -1);
}

TEST(SessionTypes200CharactersEveryUnitInOrder) {
  // 200 characters with spaces, punctuation and an emoji (a surrogate pair):
  // every UTF-16 unit goes down then up, in order, nothing else in between.
  std::string text;
  const std::string chunk = "Hi, it's 3:45 -- ok? (yes!) \xF0\x9F\x91\x8B; \"q\" #1 & 2/3 ";
  while (true) {
    std::string next = text + chunk;
    if (shs::TextCharacters(next).size() > 200) break;
    text = next;
  }
  for (char c = 'a'; shs::TextCharacters(text).size() < 200; c = c == 'z' ? 'a' : c + 1) text += c;
  CHECK(shs::TextCharacters(text).size() == 200);
  std::u16string expected;
  for (const shs::TextPiece& piece : shs::SplitText(text)) expected += piece.units;
  CHECK(expected.find(u' ') != std::u16string::npos && expected.find(u'\xD83D') != std::u16string::npos);

  Rig r;
  shs_test::LateReader app;
  int64_t clock = 0;
  shs::Typist typist(app.Ports(&clock));
  r.input.typist = &typist;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  constexpr int64_t t0 = 1'000'000;
  clock = t0;
  r.session.OnMessage(p::Text{text}, t0);
  // An app that keeps up: it reads every millisecond.
  const int64_t end = RunStrand(r, app, clock, t0, t0 + 10'000'000, [](int64_t) { return true; });
  CHECK(end > 0);
  CHECK(app.typed == expected);
  CHECK(app.injected.size() == 2 * expected.size());
  bool inOrder = app.injected.size() == 2 * expected.size();
  for (size_t i = 0; inOrder && i < expected.size(); ++i) {
    inOrder = !app.injected[2 * i].isReturn && app.injected[2 * i].unit == expected[i] && app.injected[2 * i].down &&
              app.injected[2 * i + 1].unit == expected[i] && !app.injected[2 * i + 1].down;
  }
  CHECK(inOrder);
  std::printf("  200 characters (%zu UTF-16 units) typed in %lld ms\n", expected.size(),
              static_cast<long long>((end - t0) / 1'000));
  CHECK(end - t0 <= 200 * shs::Session::kTextGapMicros + 10'000);
  CHECK(typist.timeouts() == 0);
}

TEST(SessionDesktopStateStopsVideoAndResumesWithKeyframe) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  r.session.OnDesktop(shs::DesktopState::kLocked, 100);
  CHECK(r.out.size() == 1 && r.out[0].type == 0x8E && r.out[0].payload == Bytes{1});
  CHECK(r.desktops == std::vector<shs::DesktopState>{shs::DesktopState::kLocked});
  r.session.OnDesktop(shs::DesktopState::kLocked, 150);  // no change, nothing sent
  CHECK(r.out.size() == 1);
  r.session.OnFrame(Unit(200, true, {0x42}), 210);  // no video while locked
  CHECK(r.Count(0x83) == 0);
  r.session.OnMessage(p::KeyframeRequest{}, 220);  // dropped while not active
  CHECK(r.video.keyframes == 0);
  r.session.OnDesktop(shs::DesktopState::kActive, 300);
  CHECK(r.out.back().type == 0x8E && r.out.back().payload == Bytes{0});
  CHECK(r.video.keyframes == 1);
  r.session.OnFrame(Unit(400, true, {0x42}), 410);
  CHECK(r.Count(0x83) == 1);
}

TEST(SessionLockedTooLongEndsWithBye) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.session.OnDesktop(shs::DesktopState::kLocked, 1'000'000);
  r.session.Tick(1'000'000 + shs::Session::kLockedTimeoutMicros - 1);
  CHECK(!r.closed);
  r.session.Tick(1'000'000 + shs::Session::kLockedTimeoutMicros + 1);
  CHECK(r.closed && r.session.closed());
  CHECK(r.out.back().type == 0x8F);
  CHECK(r.out.back().payload == (Bytes{3, 'l', 'o', 'c', 'k', 'e', 'd'}));
  CHECK(r.video.stops >= 1);
}

TEST(SessionPauseResume) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  r.session.OnMessage(p::Pause{}, 10);
  CHECK(r.video.stops == 1 && r.session.paused());
  r.session.OnFrame(Unit(20, false), 30);
  r.session.Tick(5'000'000);  // no heartbeat while paused
  CHECK(r.out.empty());
  r.session.OnMessage(p::Resume{}, 5'000'001);
  CHECK(r.video.starts == 2 && !r.session.paused());
  CHECK(r.out.size() >= 1 && r.out[0].type == 0x80);
}

TEST(SessionSettings) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  r.session.OnMessage(p::Settings{0, 1'000'000, 60, 0, 0}, 10);  // same size: no restart
  CHECK(r.video.starts == 1);
  CHECK(r.video.lastBps == 1'000'000 && r.video.lastFps == 60);
  r.session.OnMessage(p::Settings{0, 1'000'000, 60, 1280, 720}, 20);  // new size: restart, new Welcome
  CHECK(r.video.starts == 2 && r.video.stops == 1 && r.video.lastMaxW == 1280);
  CHECK(r.Count(0x80) == 1);
}

TEST(SessionRefineAfterStillness) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.session.OnPicture(0.5, 1'000'000);
  r.session.Tick(1'200'000);
  CHECK(r.video.refines == 0);  // not still long enough
  r.session.Tick(1'300'001);
  CHECK(r.video.refines == 1);
  r.session.Tick(1'500'000);
  CHECK(r.video.refines == 1);  // once per still picture
  // Too little changed since the last refine.
  r.session.OnPicture(0.01, 4'000'000);
  r.session.Tick(4'400'000);
  CHECK(r.video.refines == 1);
  // Small changes add up.
  r.session.OnPicture(0.015, 4'500'000);
  r.session.Tick(4'900'000);
  CHECK(r.video.refines == 2);
  // At most one every 2 s.
  r.session.OnPicture(0.9, 5'000'000);
  r.session.Tick(5'400'000);
  CHECK(r.video.refines == 2);
  r.session.Tick(6'900'001);
  CHECK(r.video.refines == 3);
}

TEST(SessionNoRefineInDataSaver) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.session.OnMessage(p::Settings{2, 0, 0, 0, 0}, 1);
  r.session.OnPicture(0.9, 1'000'000);
  r.session.Tick(2'000'000);
  CHECK(r.video.refines == 0);
}

TEST(SessionAdmitFollowsTheTransportBacklog) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.Drain(0);
  CHECK(r.session.Admit(100'000));
  shs::EncodedUnit big = Unit(100'000, true, {0x42});
  big.sample.assign(400'000, 1);  // far over a 250 ms budget at 4 Mbit/s
  r.session.OnFrame(big, 110'000);
  CHECK(!r.session.Admit(200'000));
  r.Drain(210'000);
  CHECK(r.session.Admit(300'000));
}

TEST(SessionStatsAndTiming) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  r.session.Tick(1'000'000);  // nothing changed, no frames: nothing yet
  CHECK(r.out.empty());
  r.session.Tick(2'000'001);  // heartbeat
  CHECK(r.Count(0x8A) == 1);
  r.out.clear();
  r.session.OnFrame(Unit(2'100'000, true, {0x42}), 2'105'000);
  r.Drain(2'106'000);
  r.out.clear();
  r.session.Tick(3'100'000);
  // Stats changed (frames, bytes) and frames went out: both.
  CHECK(r.Count(0x85) == 1 && r.Count(0x8A) == 1);
  for (const Msg& m : r.out) {
    if (m.type == 0x8A) {
      // capture->encoded 5000 us, encoded->sent 1000 us, rtt 0, low latency 1, 1 frame sent.
      CHECK(m.payload == (Bytes{0, 0, 0x13, 0x88, 0, 0, 0x03, 0xE8, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0}));
    }
  }
}

TEST(SessionCursor) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  r.session.OnCursor(5, 6, true);
  r.session.OnCursor(5, 6, true);
  r.session.OnCursor(7, 6, true);
  CHECK(r.Count(0x87) == 2);
  const Bytes png = {0x89, 'P', 'N', 'G'};
  r.session.OnCursorImage(1, 2, 32, 32, png);
  r.session.OnCursorImage(1, 2, 32, 32, Bytes{0x89, 'P', 'N', 'H'});
  r.session.OnCursorImage(1, 2, 32, 32, png);
  CHECK(r.Count(0x88) == 2 && r.Count(0x89) == 1);
  const uint32_t id = shs::Fnv1a(png);
  CHECK(r.out.back().payload == (Bytes{static_cast<uint8_t>(id >> 24), static_cast<uint8_t>(id >> 16),
                                       static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id)}));
}

TEST(DesktopStateFromSessionAndInputDesktop) {
  // Windows 11 keeps Desktop Duplication alive on the lock screen: the WTS
  // lock state decides, then whether the input desktop is the user's.
  CHECK(shs::DesktopFrom(/*sessionLocked=*/true, /*inputDesktopIsDefault=*/true) == shs::DesktopState::kLocked);
  CHECK(shs::DesktopFrom(true, false) == shs::DesktopState::kLocked);
  CHECK(shs::DesktopFrom(false, false) == shs::DesktopState::kSecure);
  CHECK(shs::DesktopFrom(false, true) == shs::DesktopState::kActive);
}

TEST(InputBlockedByAHigherIntegrityForeground) {
  const uint32_t medium = 0x2000, high = 0x3000, system = 0x4000, low = 0x1000;
  CHECK(!shs::InjectionBlocked(true, medium, medium));
  CHECK(!shs::InjectionBlocked(true, low, medium));
  CHECK(shs::InjectionBlocked(true, high, medium));
  CHECK(shs::InjectionBlocked(true, system, medium));
  CHECK(shs::InjectionBlocked(false, 0, medium));  // its token is closed to us: elevated
  CHECK(!shs::InjectionBlocked(true, high, high));  // an elevated host may inject
}

TEST(SessionInputBlockedNotice) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  r.session.OnInputBlocked(false);  // nothing to say: input works
  CHECK(r.out.empty());
  r.session.OnInputBlocked(true);
  CHECK(r.out.size() == 1 && r.out[0].type == 0x8C && r.out[0].payload == Bytes{1});
  r.session.OnInputBlocked(true);  // never repeated
  CHECK(r.out.size() == 1);
  r.session.OnInputBlocked(false);
  CHECK(r.out.size() == 2 && r.out[1].payload == Bytes{0});
  // While the desktop is not active DesktopState says it all.
  r.session.OnDesktop(shs::DesktopState::kLocked, 10);
  r.out.clear();
  r.session.OnInputBlocked(true);
  CHECK(r.Count(0x8C) == 0);
}

TEST(SessionFnv1a) {
  CHECK(shs::Fnv1a({}) == 0x811C9DC5u);
  CHECK(shs::Fnv1a({'a'}) == 0xE40C292Cu);
}

TEST(SessionCloseReleasesInputAndStopsVideo) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.session.Close();
  CHECK(r.video.stops == 1);
  CHECK(!r.input.calls.empty() && r.input.calls.back() == "release");
  r.session.Close();  // twice is fine
  CHECK(r.video.stops == 1);
}

TEST(SessionStartFailureSaysPermissionMissing) {
  struct Failing : FakeVideo {
    shs::VideoStart Start(int, int, int64_t, int) override {
      shs::VideoStart s;
      s.error = "screen capture did not start";
      return s;
    }
  };
  Failing video;
  FakeInput input;
  std::vector<Msg> out;
  bool closed = false;
  shs::Session s(shs::Session::Ports{[&](p::Bytes b) { out.push_back({b[0], Bytes(b.begin() + 5, b.end())}); },
                                     [&] { closed = true; }, &video, &input, nullptr, nullptr});
  s.Begin(Hello(), shs::DesktopState::kActive, 0);
  CHECK(closed && out.size() == 1 && out[0].type == 0x8F && out[0].payload[0] == 5);
}

}  // namespace
