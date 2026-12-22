#include <cstdint>
#include <cstdio>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "check.h"
#include "late_reader.h"
#include "screen_host/session.h"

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
    s.displayWidth = displayW;
    s.displayHeight = displayH;
    fullW = encodeW = s.width;
    fullH = encodeH = s.height;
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

  // Regions: the display it reports, what it was told, and frames it encodes
  // (synthetic: the size the encoder would produce, and the epoch).
  int displayW = 0, displayH = 0;
  bool regions = true;
  struct Told {
    bool whole;
    shs::RegionPlan plan;
    uint32_t epoch;
  };
  std::vector<Told> told;
  int encodeW = 0, encodeH = 0;
  uint32_t epoch = 0;
  bool SetRegion(const shs::RegionPlan* plan, uint32_t e) override {
    if (!regions) return false;
    told.push_back({plan == nullptr, plan ? *plan : shs::RegionPlan{}, e});
    encodeW = plan ? plan->output.width : fullW;
    encodeH = plan ? plan->output.height : fullH;
    epoch = e;
    return true;
  }
  int fullW = 0, fullH = 0;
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
  // When set, Text also types through it (as the Windows injector does).
  std::function<void(const std::string&)> type;
  void Text(const std::string& t) override {
    calls.push_back("text " + t);
    if (type) type(t);
  }
  void Clipboard(const std::string& t) override { calls.push_back("clipboard " + t); }
  void ReleaseAll() override { calls.push_back("release"); }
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
            },
            nullptr, nullptr}) {}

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

// Session -> CharacterKeys -> a late reader. The strand pumps when input is
// due (1 ms steps); the app reads when readsAt says so, and once at the end.
std::u16string TypeInto(shs_test::LateReader& app, const std::string& text, const shs::LayoutLookup& layout,
                        const std::function<bool(int64_t)>& readsAt, int64_t* tookMicros = nullptr) {
  Rig r;
  r.input.type = [&](const std::string& c) {
    for (const auto& batch : shs::CharacterKeys(c, layout, shs::HeldModifiers{})) app.Send(batch);
  };
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  constexpr int64_t t0 = 1'000'000;
  r.session.OnMessage(p::Text{text}, t0);
  int64_t t = t0;
  for (; t <= t0 + 10'000'000; t += 1'000) {
    if (readsAt(t - t0)) app.Read();
    const int64_t due = r.session.InputDueMicros();
    if (due < 0) break;
    if (due <= t) r.session.PumpInput(t);
  }
  if (tookMicros) *tookMicros = t - t0;
  app.Read();
  return app.typed;
}

TEST(SessionLateReaderGetsTheFieldResultFromUnicodeEvents) {
  // Tier B 2026-12-06: " tierb ok" from the phone arrived in Notepad as
  // " bbbbb kk". As Unicode events 8 ms apart, an app that reads at 4, 44,
  // 50 and 84 ms gets exactly that: every packet it had not read yet reads
  // as the newest one.
  shs_test::LateReader app;
  const std::set<int64_t> reads{4'000, 44'000, 50'000, 84'000};
  CHECK(TypeInto(app, " tierb ok", shs_test::NoLayout, [&](int64_t t) { return reads.count(t) > 0; }) ==
        u" bbbbb kk");
}

TEST(SessionLateReaderGetsTheTextExactlyFromLayoutKeys) {
  // The same app and the same reads: real key events type their own keys.
  shs_test::LateReader app;
  const std::set<int64_t> reads{4'000, 44'000, 50'000, 84'000};
  CHECK(TypeInto(app, " tierb ok", shs_test::UsLayout, [&](int64_t t) { return reads.count(t) > 0; }) ==
        u" tierb ok");
  shs_test::LateReader late;  // reads once, after everything; Shift included
  CHECK(TypeInto(late, "Hello, World! (OK?) ~_~", shs_test::UsLayout, [](int64_t) { return false; }) ==
        u"Hello, World! (OK?) ~_~");
}

TEST(SessionLateReaderStillMisreadsUnicodeEventsItFallsBehindOn) {
  // Known limit of the Unicode path (emoji, other scripts): an app that
  // reads late still takes unread packets as the newest one. A surrogate
  // pair's four events go at once, so its high unit reads as the low one.
  // The layout path is not affected.
  shs_test::LateReader app;
  const std::u16string misread{u'a', char16_t(0xDC4B), char16_t(0xDC4B)};
  CHECK(TypeInto(app, "a\xF0\x9F\x91\x8B", shs_test::UsLayout, [](int64_t) { return false; }) == misread);
}

TEST(SessionTypes200CharactersAsExactKeyEvents) {
  // 200 characters with spaces, punctuation and an emoji on a US layout:
  // ASCII as its key (Shift around it where needed), the emoji as Unicode,
  // one unit event per SendInput.
  std::string text;
  const std::string chunk = "Hi, it's 3:45 -- ok? (yes!) \xF0\x9F\x91\x8B; \"q\" #1 & 2/3 ";
  while (shs::TextCharacters(text + chunk).size() <= 200) text += chunk;
  for (char c = 'a'; shs::TextCharacters(text).size() < 200; c = c == 'z' ? 'a' : c + 1) text += c;
  CHECK(shs::TextCharacters(text).size() == 200);

  using shs::TypedKey;
  std::vector<std::vector<TypedKey>> expected;
  std::u16string expectedText;
  for (const std::string& c : shs::TextCharacters(text)) {
    if (c == "\xF0\x9F\x91\x8B") {
      for (char16_t u : {char16_t(0xD83D), char16_t(0xDC4B)}) {
        expected.push_back({TypedKey{TypedKey::kUnicode, u, 0, false, true}});
        expected.push_back({TypedKey{TypedKey::kUnicode, u, 0, false, false}});
      }
      expectedText += u"\U0001F44B";
      continue;
    }
    CHECK(c.size() == 1);
    for (const shs_test::UsKey& k : shs_test::UsKeys()) {
      if (k.ch != c[0]) continue;
      std::vector<TypedKey> b;
      if (k.shift) b.push_back(TypedKey{TypedKey::kScan, 0x2A, 0, false, true});
      b.push_back(TypedKey{TypedKey::kVk, k.vk, k.scan, false, true});
      b.push_back(TypedKey{TypedKey::kVk, k.vk, k.scan, false, false});
      if (k.shift) b.push_back(TypedKey{TypedKey::kScan, 0x2A, 0, false, false});
      expected.push_back(b);
    }
    expectedText += static_cast<char16_t>(c[0]);
  }
  CHECK(expectedText.find(u"\U0001F44B") != std::u16string::npos && expectedText.find(u' ') != std::u16string::npos);
  shs_test::LateReader app;
  app.keepsUp = true;  // an app that keeps up
  int64_t took = 0;
  const std::u16string typed = TypeInto(app, text, shs_test::UsLayout, [](int64_t) { return false; }, &took);
  CHECK(app.sends == expected);
  CHECK(typed == expectedText);
  std::printf("  200 characters: %zu SendInput calls, typed in %lld ms\n", app.sends.size(),
              static_cast<long long>(took / 1'000));
  CHECK(took <= 200 * shs::Session::kTextGapMicros);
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

TEST(SessionHostClipboardGoesToTheClient) {
  Rig r;
  r.session.Begin(Hello(), shs::DesktopState::kActive, 0);
  r.out.clear();
  const std::string text = "copied on the host \xE4\xBD\xA0";
  r.session.OnHostClipboard(text);
  CHECK(r.out.size() == 1 && r.out[0].type == 0x84);
  CHECK(!r.out.empty() && r.out[0].payload == Bytes(text.begin(), text.end()));
  // Nothing empty, malformed or larger than the limit.
  r.session.OnHostClipboard("");
  r.session.OnHostClipboard("\xC3\x28");
  r.session.OnHostClipboard(std::string(shs::Session::kMaxHostClipboardBytes + 1, 'x'));
  CHECK(r.out.size() == 1);
  r.session.OnHostClipboard(std::string(shs::Session::kMaxHostClipboardBytes, 'x'));
  CHECK(r.Count(0x84) == 2);
  // Paused: still sent (it is not video).
  r.session.OnMessage(p::Pause{}, 1);
  r.out.clear();
  r.session.OnHostClipboard("while paused");
  CHECK(r.Count(0x84) == 1);
  r.session.OnMessage(p::Resume{}, 2);
  // Not while the desktop is locked: nothing leaves a locked desktop.
  r.session.OnDesktop(shs::DesktopState::kLocked, 10);
  r.out.clear();
  r.session.OnHostClipboard("from the lock screen");
  CHECK(r.Count(0x84) == 0);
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
                                     [&] { closed = true; }, &video, &input, nullptr, nullptr, nullptr,
                                     nullptr});
  s.Begin(Hello(), shs::DesktopState::kActive, 0);
  CHECK(closed && out.size() == 1 && out[0].type == 0x8F && out[0].payload[0] == 5);
}

// Regions (zoom): RegionRequest -> crop at native density, Region to the
// client, frames of the old encoder dropped, one refine per region change.

Bytes RegionPayload(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
  return Bytes{static_cast<uint8_t>(x >> 8), static_cast<uint8_t>(x), static_cast<uint8_t>(y >> 8),
               static_cast<uint8_t>(y), static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w),
               static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h)};
}

// A Rig on a 3840x2160 display sent as 1920x1080, with the first frame out.
struct RegionRig : Rig {
  explicit RegionRig(uint8_t preset = 0) {
    video.displayW = 3840;
    video.displayH = 2160;
    std::vector<p::ClientMessage> early;
    if (preset) early.push_back(p::Settings{preset, 0, 0, 0, 0});
    session.Begin(Hello(), shs::DesktopState::kActive, 0, early);
    Encode(10'000, true);
  }
  // The pipeline encodes a picture: a frame at its current epoch (keyframes
  // carry parameter sets of the encoder's size).
  void Encode(int64_t t, bool key) {
    shs::EncodedUnit u = Unit(t, key, key ? Bytes{0x42, static_cast<uint8_t>(video.encodeW >> 4)} : Bytes{});
    u.epoch = video.epoch;
    session.OnFrame(u, t);
  }
};

shs::EncodedUnit At(int64_t t, bool key, uint32_t epoch, uint8_t sps) {
  shs::EncodedUnit u = Unit(t, key, key ? Bytes{0x42, sps} : Bytes{});
  u.epoch = epoch;
  return u;
}

TEST(SessionRegionCropsAtNativeDensityAndTellsTheClient) {
  RegionRig r;
  r.out.clear();
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 100'000);
  CHECK(r.video.told.size() == 1);
  if (r.video.told.size() == 1) {
    const auto& t = r.video.told[0];
    CHECK(!t.whole && t.epoch == 1);
    CHECK((t.plan.source == shs::Rect{160, 120, 480, 360}));
    // Output size == region size at the display's density.
    CHECK((t.plan.output == shs::Size{320, 240}));
    CHECK(r.video.encodeW == 320 && r.video.encodeH == 240);
  }
  CHECK((r.Types() == std::vector<uint8_t>{0x8B}));  // Region, no new Welcome
  if (!r.out.empty()) CHECK(r.out[0].payload == RegionPayload(80, 60, 160, 120));
  // An odd request: the even region around it.
  r.out.clear();
  r.session.OnMessage(p::RegionRequest{81, 61, 161, 121}, 200'000);
  CHECK(r.video.told.size() == 2 && r.video.told.back().epoch == 2);
  CHECK(r.out.size() == 1 && r.out[0].type == 0x8B && r.out[0].payload == RegionPayload(80, 60, 162, 122));
  // The same region again: nothing to do.
  r.out.clear();
  r.session.OnMessage(p::RegionRequest{80, 60, 162, 122}, 250'000);
  CHECK(r.video.told.size() == 2 && r.out.empty());
  // Width 0: the whole picture again, at full size.
  r.session.OnMessage(p::RegionRequest{0, 0, 0, 0}, 300'000);
  CHECK(r.video.told.size() == 3 && r.video.told.back().whole && r.video.told.back().epoch == 3);
  CHECK(r.video.encodeW == 1920 && r.video.encodeH == 1080);
  CHECK(r.out.size() == 1 && r.out[0].type == 0x8B && r.out[0].payload == RegionPayload(0, 0, 0, 0));
  // Already whole: nothing.
  r.session.OnMessage(p::RegionRequest{0, 0, 0, 0}, 400'000);
  CHECK(r.video.told.size() == 3 && r.out.size() == 1);
  CHECK(r.Count(0x80) == 0);  // input and cursor stay in full-picture pixels
}

TEST(SessionRegionDropsFramesOfTheOldEncoder) {
  RegionRig r;
  r.out.clear();
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 100'000);
  r.out.clear();
  // Late frames of the whole-picture encoder (epoch 0): dropped.
  r.session.OnFrame(At(90'000, false, 0, 0), 101'000);
  r.session.OnFrame(At(95'000, true, 0, 0x78), 102'000);
  CHECK(r.Count(0x83) == 0 && r.Count(0x82) == 0);
  // The region encoder's keyframe: its parameter sets first, then the frame.
  r.session.OnFrame(At(110'000, true, 1, 0x14), 120'000);
  CHECK((r.Types() == std::vector<uint8_t>{0x82, 0x83}));
  r.session.OnFrame(At(130'000, false, 1, 0), 140'000);
  CHECK(r.Count(0x83) == 2);
  // Back to the whole picture: parameter sets again even if they match the
  // first encoder's.
  r.session.OnMessage(p::RegionRequest{0, 0, 0, 0}, 200'000);
  r.out.clear();
  r.session.OnFrame(At(205'000, false, 1, 0), 206'000);
  CHECK(r.out.empty());
  r.session.OnFrame(At(210'000, true, 2, 0x78), 220'000);
  CHECK((r.Types() == std::vector<uint8_t>{0x82, 0x83}));
}

TEST(SessionRefinesTheNewRegionWithin500Ms) {
  RegionRig r;
  // A refine of the whole picture just went out (the 2 s interval runs).
  r.session.OnPicture(0.5, 100'000);
  r.session.Tick(400'001);
  CHECK(r.video.refines == 1);
  // Zoom at 1.0 s; the region's first picture is the current one.
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 1'000'000);
  r.session.Tick(1'200'000);
  CHECK(r.video.refines == 1);  // not still long enough
  r.session.Tick(1'300'001);
  CHECK(r.video.refines == 2);  // 0.3 s after the change, inside the 2 s interval
  r.session.Tick(1'900'000);
  CHECK(r.video.refines == 2);  // once
  // Small changes in the region: the usual rules again (2 % rows, 2 s).
  r.session.OnPicture(0.01, 2'000'000);
  r.session.Tick(2'400'000);
  CHECK(r.video.refines == 2);
}

TEST(SessionRefinesTheWholePictureAgainWithin500Ms) {
  RegionRig r;
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 100'000);
  r.session.Tick(400'001);
  CHECK(r.video.refines == 1);
  r.session.OnMessage(p::RegionRequest{0, 0, 0, 0}, 700'000);
  r.session.Tick(1'000'001);
  CHECK(r.video.refines == 2);
}

TEST(SessionRefinesTwoRegionChanges600MsApart) {
  RegionRig r;
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 1'000'000);
  for (int64_t t = 1'000'000; t <= 1'600'000; t += 50'000) r.session.Tick(t);
  CHECK(r.video.refines == 1);
  r.session.OnMessage(p::RegionRequest{0, 0, 160, 100}, 1'600'000);
  // A picture in the new region postpones its refine to 0.3 s after it.
  r.session.OnPicture(0.3, 1'650'000);
  r.session.Tick(1'900'000);
  CHECK(r.video.refines == 1);
  for (int64_t t = 1'950'000; t <= 2'100'000; t += 50'000) r.session.Tick(t);
  CHECK(r.video.refines == 2);  // within 0.4 s of the second change
}

TEST(SessionRefinesOncePerRegionChangeInDataSaver) {
  RegionRig r(2);
  r.session.OnPicture(0.9, 100'000);
  r.session.Tick(1'000'000);
  CHECK(r.video.refines == 0);  // Data saver: no refine while still
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 1'000'000);
  r.session.Tick(1'300'001);
  CHECK(r.video.refines == 1);  // the region's one refine
  r.session.OnPicture(0.9, 1'500'000);
  for (int64_t t = 1'500'000; t <= 4'500'000; t += 100'000) r.session.Tick(t);
  CHECK(r.video.refines == 1);  // later changes: none
  r.session.OnMessage(p::RegionRequest{0, 0, 0, 0}, 5'000'000);
  for (int64_t t = 5'000'000; t <= 8'000'000; t += 100'000) r.session.Tick(t);
  CHECK(r.video.refines == 2);  // the next region change: one more, then still
}

TEST(SessionRegionRefineWaitsForTheLink) {
  RegionRig r;
  shs::EncodedUnit big = Unit(50'000, false);
  big.sample.assign(400'000, 1);  // over the send budget
  r.session.OnFrame(big, 60'000);
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 100'000);
  r.session.Tick(400'001);
  CHECK(r.video.refines == 0);
  r.Drain(450'000);
  r.session.Tick(500'000);
  CHECK(r.video.refines == 1);
}

TEST(SessionRegionOnlyWhileActiveAndSupported) {
  {
    RegionRig r;
    r.session.OnMessage(p::Pause{}, 100'000);
    r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 110'000);
    CHECK(r.video.told.empty());
  }
  {
    RegionRig r;
    r.session.OnDesktop(shs::DesktopState::kLocked, 100'000);
    r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 110'000);
    CHECK(r.video.told.empty() && r.Count(0x8B) == 0);
  }
  {
    // A pipeline without regions: the client keeps zooming the whole picture.
    RegionRig r;
    r.video.regions = false;
    r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 100'000);
    CHECK(r.Count(0x8B) == 0);
    r.session.Tick(500'000);
    CHECK(r.video.refines == 0);
  }
}

TEST(SessionCaptureRestartDropsTheRegion) {
  RegionRig r;
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 100'000);
  r.session.OnMessage(p::Pause{}, 200'000);
  r.out.clear();
  r.session.OnMessage(p::Resume{}, 300'000);
  // Welcome, then Region 0 (docs/screen-protocol.md).
  CHECK(r.out.size() >= 2 && r.out[0].type == 0x80);
  CHECK(r.Count(0x8B) == 1);
  for (const Msg& m : r.out) {
    if (m.type == 0x8B) CHECK(m.payload == RegionPayload(0, 0, 0, 0));
  }
  // The region is gone: clearing it again does nothing; a new one is a change.
  r.out.clear();
  r.session.OnMessage(p::RegionRequest{0, 0, 0, 0}, 400'000);
  CHECK(r.out.empty() && r.video.told.size() == 1);
  r.session.OnMessage(p::RegionRequest{80, 60, 160, 120}, 500'000);
  CHECK(r.video.told.size() == 2 && r.Count(0x8B) == 1);
  // A new size from Settings restarts capture too.
  r.out.clear();
  r.session.OnMessage(p::Settings{0, 0, 0, 1280, 720}, 600'000);
  CHECK(r.Count(0x80) == 1 && r.Count(0x8B) == 1);
  // Frames after a restart keep the epoch the pipeline was last told.
  r.out.clear();
  r.session.OnFrame(At(700'000, true, r.video.epoch, 0x50), 710'000);
  CHECK(r.Count(0x83) == 1);
}

}  // namespace
