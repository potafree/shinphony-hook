// The Linux host's session wiring end to end on loopback ports 47380-47389:
// the pointer's position and shapes (CursorImage once, CursorShape after),
// none with an embedded cursor, input to the session's backend, the host
// clipboard to the client, InputBlocked (and status.json), and the desktop
// lock from logind (fake services on a private bus).
#include <gio/gio.h>

#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "fake_bus.h"
#include "screen_host/host_linux.h"
#include "screen_host/posix_fs.h"
#include "screen_host/protocol.h"
#include "test_util.h"

namespace {

using shs_test::Bytes;
using shs_test::TempDir;
namespace p = shs::proto;

// Synthetic frames plus a pointer that moves every frame, an arrow for ten
// frames, an I-beam for ten, then the arrow again.
class CursorSource : public shs::FrameSource {
 public:
  CursorSource(std::unique_ptr<shs::FrameSource> inner, bool embedded)
      : inner_(std::move(inner)), embedded_(embedded) {}
  bool Start(std::string* e) override { return inner_->Start(e); }
  void Stop() override { inner_->Stop(); }
  bool Next(int timeoutMs, shs::FrameInfo* info) override {
    if (!inner_->Next(timeoutMs, info)) return false;
    ++n_;
    if (embedded_) return true;  // the portal gives no cursor metadata then
    info->cursorUpdated = true;
    info->cursorVisible = true;
    info->cursorX = 10 + n_;
    info->cursorY = 20;
    if (n_ == 1 || n_ == 11 || n_ == 21) {
      info->cursorShapeUpdated = true;
      const bool beam = n_ == 11;
      info->cursorShape = Shape(beam ? 8 : 24, beam ? 32 : 24, beam ? 255 : 0);
      info->cursorHotX = beam ? 4 : 1;
      info->cursorHotY = beam ? 16 : 1;
    }
    return true;
  }
  bool Acquire(shs::Picture* pic, bool cpu) override { return inner_->Acquire(pic, cpu); }
  void Release() override { inner_->Release(); }
  int width() const override { return inner_->width(); }
  int height() const override { return inner_->height(); }
  bool cursorEmbedded() const override { return embedded_; }

 private:
  static shs::CursorBitmap Shape(int w, int h, uint8_t v) {
    shs::CursorBitmap c;
    c.width = w;
    c.height = h;
    for (int i = 0; i < w * h; ++i) c.rgba.insert(c.rgba.end(), {v, v, v, 255});
    return c;
  }
  std::unique_ptr<shs::FrameSource> inner_;
  bool embedded_;
  int n_ = 0;
};

struct Shared {
  std::mutex mu;
  std::vector<std::string> log;
  std::function<void(std::string)> toClient;
  void Add(std::string s) {
    std::lock_guard<std::mutex> lock(mu);
    log.push_back(std::move(s));
  }
  bool Has(const std::string& s) {
    std::lock_guard<std::mutex> lock(mu);
    return std::find(log.begin(), log.end(), s) != log.end();
  }
};

class LogBackend : public shs::InputBackend {
 public:
  explicit LogBackend(Shared* s) : s_(s), km_(shs::XkbKeymap::FromNames("us")) {}
  const char* name() const override { return "log"; }
  void MoveTo(double fx, double fy) override {
    char b[64];
    std::snprintf(b, sizeof b, "move %.3f %.3f", fx, fy);
    s_->Add(b);
  }
  void Button(uint32_t c, bool d) override { s_->Add("button " + std::to_string(c) + (d ? " down" : " up")); }
  void Scroll(int dx, int dy) override { s_->Add("scroll " + std::to_string(dx) + " " + std::to_string(dy)); }
  void Key(uint32_t c, bool d) override { s_->Add("key " + std::to_string(c) + (d ? " down" : " up")); }
  const shs::XkbKeymap* keymap() const override { return km_.get(); }

 private:
  Shared* s_;
  std::unique_ptr<shs::XkbKeymap> km_;
};

class LogClipboard : public shs::PasteClipboard {
 public:
  explicit LogClipboard(Shared* s) : s_(s) {}
  void SetFromClient(const std::string& t) override { s_->Add("clipboard " + t); }
  uint64_t BeginPaste(const std::string& r) override {
    s_->Add("paste " + r);
    return 0;
  }
  bool WaitServed(uint64_t, int) override { return true; }
  void EndPaste() override {}

 private:
  Shared* s_;
};

shs::InputConnectorFactory LogInput(Shared* s, uint32_t devices) {
  return [s, devices](std::function<void(std::string)> toClient) {
    {
      std::lock_guard<std::mutex> lock(s->mu);
      s->toClient = toClient;
    }
    return [s, devices](const shs::InputLink::Snapshot&) {
      shs::InputParts parts;
      parts.portal = true;
      parts.devices = devices;
      if (devices) parts.backend = std::make_unique<LogBackend>(s);
      parts.clipboard = std::make_unique<LogClipboard>(s);
      return parts;
    };
  };
}

shs::ScreenHost::Options Options(const std::string& dir, bool embedded) {
  shs::ScreenHost::Options o;
  o.stateDir = dir;
  o.server.firstPort = 47380;
  o.server.lastPort = 47389;
  o.encoder = shs::EncoderKind::kOpenH264;
  o.sources = [embedded](bool, std::string*) -> std::unique_ptr<shs::FrameSource> {
    return std::make_unique<CursorSource>(shs::MakeSyntheticSource(640, 360, 30), embedded);
  };
  return o;
}

std::string Arm(const std::string& stateDir, const std::string& token, const std::string& nonce) {
  const std::string dir = stateDir + "/screen-host/tickets";
  shs::posixfs::WritePrivateFileAtomic(dir, nonce + ".json",
                                       "{\"v\":1,\"token\":\"" + token + "\",\"nonce\":\"" + nonce + "\"}");
  const std::string ack = dir + "/" + nonce + ".ack";
  for (int i = 0; i < 300 && !shs_test::Exists(ack); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  return shs_test::ReadFile(ack);
}

std::string Status(const std::string& dir) { return shs_test::ReadFile(dir + "/screen-host/status.json"); }

// A client of the host: Hello, then whatever comes.
struct Client {
  int s = -1;
  std::vector<std::pair<uint8_t, Bytes>> got;
  Client(int port, const std::string& token) {
    s = shs_test::Connect(port, 100);
    shs_test::SendAll(s, p::EncodeClient(p::Hello{1, token, 640, 360}));
  }
  ~Client() {
    if (s >= 0) close(s);
  }
  void Send(const p::ClientMessage& m) { shs_test::SendAll(s, p::EncodeClient(m)); }
  size_t Count(uint8_t type) const {
    size_t n = 0;
    for (const auto& m : got) n += m.first == type;
    return n;
  }
  // Reads until pred holds or ms passed.
  template <typename F>
  bool Until(F pred, int ms = 4000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!pred() && std::chrono::steady_clock::now() < end) {
      for (auto& m : shs_test::ReadMessages(s, 1)) got.push_back(std::move(m));
    }
    return pred();
  }
  const Bytes* Last(uint8_t type) const {
    for (auto it = got.rbegin(); it != got.rend(); ++it) {
      if (it->first == type) return &it->second;
    }
    return nullptr;
  }
};

template <typename F>
bool Eventually(F f, int ms = 3000) {
  for (int i = 0; i < ms / 10 && !f(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  return f();
}

}  // namespace

TEST(HostSendsThePointersPositionAndShapes) {
  TempDir tmp;
  Shared shared;
  shs::ScreenHost::Options o = Options(tmp.path(), false);
  o.input = LogInput(&shared, shs::kPortalKeyboard | shs::kPortalPointer);
  shs::ScreenHost host(o);
  CHECK(host.Start(true));
  const std::string token(64, 'c');
  CHECK(Arm(tmp.path(), token, "00000000000000c1") == shs::AckJson(shs::TicketAck::kOk));
  Client c(host.port(), token);
  CHECK(c.Until([&] { return c.Count(0x89) >= 1; }));
  CHECK(c.Count(0x80) == 1 && c.Count(0x87) >= 10);
  CHECK(c.Count(0x88) == 2);  // the arrow and the I-beam once each, the arrow again by id
  // CursorImage: u32 id, u16 hotX, hotY, width, height (video pixels), PNG.
  bool sized = false;
  for (const auto& m : c.got) {
    if (m.first != 0x88 || m.second.size() < 12) continue;
    const int w = (m.second[8] << 8) | m.second[9], h = (m.second[10] << 8) | m.second[11];
    sized = w <= shs::kCursorMaxSide && h <= shs::kCursorMaxSide && m.second[12] == 0x89 && m.second[13] == 'P';
    if (!sized) break;
  }
  CHECK(sized);
  host.Stop();
}

TEST(HostSendsNoCursorWhenThePortalEmbedsIt) {
  TempDir tmp;
  Shared shared;
  shs::ScreenHost::Options o = Options(tmp.path(), true);
  o.input = LogInput(&shared, shs::kPortalKeyboard | shs::kPortalPointer);
  shs::ScreenHost host(o);
  CHECK(host.Start(true));
  const std::string token(64, 'd');
  CHECK(Arm(tmp.path(), token, "00000000000000d1") == shs::AckJson(shs::TicketAck::kOk));
  Client c(host.port(), token);
  CHECK(c.Until([&] { return c.Count(0x83) >= 15; }));
  CHECK(c.Count(0x87) == 0 && c.Count(0x88) == 0 && c.Count(0x89) == 0);
  host.Stop();
}

TEST(HostInputGoesToTheBackendAndTheHostClipboardToTheClient) {
  TempDir tmp;
  Shared shared;
  shs::ScreenHost::Options o = Options(tmp.path(), false);
  o.input = LogInput(&shared, shs::kPortalKeyboard | shs::kPortalPointer);
  shs::ScreenHost host(o);
  CHECK(host.Start(true));
  const std::string token(64, 'e');
  CHECK(Arm(tmp.path(), token, "00000000000000e1") == shs::AckJson(shs::TicketAck::kOk));
  Client c(host.port(), token);
  CHECK(c.Until([&] { return c.Count(0x83) >= 1; }));
  c.Send(p::Pointer{320, 180, 1});
  c.Send(p::Pointer{320, 180, 0});
  c.Send(p::Text{"a"});
  c.Send(p::Clipboard{"nonce-A"});
  CHECK(Eventually([&] { return shared.Has("clipboard nonce-A"); }));
  CHECK(shared.Has("move 0.500 0.500") && shared.Has("button 272 down") && shared.Has("button 272 up"));
  CHECK(shared.Has("key 30 down") && shared.Has("key 30 up"));
  std::function<void(std::string)> toClient;
  {
    std::lock_guard<std::mutex> lock(shared.mu);
    toClient = shared.toClient;
  }
  CHECK(toClient != nullptr);
  if (toClient) toClient("nonce-B");
  CHECK(c.Until([&] { return c.Count(0x84) >= 1; }));
  const Bytes* clip = c.Last(0x84);
  CHECK(clip && std::string(clip->begin(), clip->end()) == "nonce-B");
  host.Stop();
}

TEST(HostInputBlockedWithoutDevices) {
  TempDir tmp;
  Shared shared;
  shs::ScreenHost::Options o = Options(tmp.path(), false);
  o.input = LogInput(&shared, 0);  // the screen was shared, no keyboard or pointer
  shs::ScreenHost host(o);
  CHECK(host.Start(true));
  const std::string token(64, 'f');
  CHECK(Arm(tmp.path(), token, "00000000000000f1") == shs::AckJson(shs::TicketAck::kOk));
  Client c(host.port(), token);
  CHECK(c.Until([&] { return c.Count(0x8C) >= 1; }));
  const Bytes* b = c.Last(0x8C);
  CHECK(b && *b == Bytes{1});
  CHECK(Eventually([&] { return Status(tmp.path()).find("\"input\":false") != std::string::npos; }));
  CHECK(Status(tmp.path()).find("\"screen\":true") != std::string::npos);
  host.Stop();
}

TEST(HostFollowsTheDesktopLock) {
  shs_test::PrivateBus bus;
  if (bus.address().empty()) {
    std::fprintf(stderr, "  host desktop lock: no dbus-daemon, skipped\n");
    return;
  }
  shs_test::FakeService logind(bus.address(), {"org.freedesktop.login1"});
  CHECK(logind.ok());
  if (!logind.ok()) return;
  const char* session = "/org/freedesktop/login1/session/_32";
  logind.Add("/org/freedesktop/login1",
             "<interface name='org.freedesktop.login1.Manager'>"
             "<method name='GetSessionByPID'><arg type='u' direction='in'/><arg type='o' direction='out'/></method>"
             "</interface>");
  logind.Add(session,
             "<interface name='org.freedesktop.login1.Session'>"
             "<property name='Type' type='s' access='read'/><property name='LockedHint' type='b' access='read'/>"
             "</interface>");
  logind.SetMethod("org.freedesktop.login1.Manager.GetSessionByPID",
                   [session](const std::string&, GVariant*) { return g_variant_new("(o)", session); });
  logind.SetProperty(session, "org.freedesktop.login1.Session", "Type", g_variant_new_string("wayland"));
  logind.SetProperty(session, "org.freedesktop.login1.Session", "LockedHint", g_variant_new_boolean(FALSE));
  logind.Run();

  TempDir tmp;
  Shared shared;
  shs::ScreenHost::Options o = Options(tmp.path(), false);
  o.input = LogInput(&shared, shs::kPortalKeyboard | shs::kPortalPointer);
  o.watchDesktop = true;
  o.desktopWatch.systemBus = o.desktopWatch.sessionBus = bus.address();
  shs::ScreenHost host(o);
  CHECK(host.Start(true));
  const std::string token(64, '1');
  CHECK(Arm(tmp.path(), token, "0000000000000011") == shs::AckJson(shs::TicketAck::kOk));
  Client c(host.port(), token);
  CHECK(c.Until([&] { return c.Count(0x83) >= 1; }));
  logind.Change(session, "org.freedesktop.login1.Session", "LockedHint", g_variant_new_boolean(TRUE));
  CHECK(c.Until([&] { return c.Count(0x8E) >= 1; }));
  const Bytes* d = c.Last(0x8E);
  CHECK(d && *d == Bytes{1});
  CHECK(Eventually([&] { return Status(tmp.path()).find("\"desktop\":\"locked\"") != std::string::npos; }));
  // A ticket while locked says so.
  CHECK(Arm(tmp.path(), std::string(64, '2'), "0000000000000012") == shs::AckJson(shs::TicketAck::kLocked));
  logind.Change(session, "org.freedesktop.login1.Session", "LockedHint", g_variant_new_boolean(FALSE));
  CHECK(c.Until([&] { return c.Count(0x8E) >= 2; }));
  d = c.Last(0x8E);
  CHECK(d && *d == Bytes{0});
  const size_t frames = c.Count(0x83);
  CHECK(c.Until([&] { return c.Count(0x83) > frames; }));  // video again
  CHECK(Eventually([&] { return Status(tmp.path()).find("\"desktop\":\"active\"") != std::string::npos; }));
  host.Stop();
}
