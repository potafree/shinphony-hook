// LinuxInput against a fake backend and clipboard: pointer coordinates and
// buttons, scroll, keysyms to keymap keys (or keysyms), committed text in
// its tiers (keys, one paste per run, keysyms, dropped), release, a new
// capture, and InputBlocked. Also the D-Bus fallback's calls on a fake
// portal (private bus).
#include <gio/gio.h>

#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "fake_bus.h"
#include "screen_host/input_linux.h"

namespace {

using Log = std::vector<std::string>;

struct Shared {
  std::mutex mu;
  Log log;
  shs::EisState eis = shs::EisState::kNone;
  void Add(std::string s) {
    std::lock_guard<std::mutex> lock(mu);
    log.push_back(std::move(s));
  }
  Log Take() {
    std::lock_guard<std::mutex> lock(mu);
    Log out;
    out.swap(log);
    return out;
  }
};

class FakeBackend : public shs::InputBackend {
 public:
  FakeBackend(Shared* s, bool keysyms) : s_(s), keysyms_(keysyms), km_(shs::XkbKeymap::FromNames("us")) {}
  const char* name() const override { return "fake"; }
  void MoveTo(double fx, double fy) override {
    char b[64];
    std::snprintf(b, sizeof b, "move %.3f %.3f", fx, fy);
    s_->Add(b);
  }
  void Button(uint32_t code, bool down) override {
    s_->Add("button " + std::to_string(code) + (down ? " down" : " up"));
  }
  void Scroll(int dx, int dy) override { s_->Add("scroll " + std::to_string(dx) + " " + std::to_string(dy)); }
  void Key(uint32_t code, bool down) override { s_->Add("key " + std::to_string(code) + (down ? " down" : " up")); }
  bool Keysym(uint32_t sym, bool down) override {
    if (!keysyms_) return false;
    char b[64];
    std::snprintf(b, sizeof b, "keysym 0x%x %s", sym, down ? "down" : "up");
    s_->Add(b);
    return true;
  }
  bool keysyms() const override { return keysyms_; }
  const shs::XkbKeymap* keymap() const override { return km_.get(); }
  shs::EisState eis() const override {
    std::lock_guard<std::mutex> lock(s_->mu);
    return s_->eis;
  }

 private:
  Shared* s_;
  bool keysyms_;
  std::unique_ptr<shs::XkbKeymap> km_;
};

class FakeClipboard : public shs::PasteClipboard {
 public:
  explicit FakeClipboard(Shared* s) : s_(s) {}
  void SetFromClient(const std::string& t) override { s_->Add("clipboard " + t); }
  uint64_t BeginPaste(const std::string& run) override {
    s_->Add("paste " + run);
    return served_;
  }
  bool WaitServed(uint64_t, int) override {
    ++served_;
    s_->Add("served");
    return true;
  }
  void EndPaste() override { s_->Add("restore"); }

 private:
  Shared* s_;
  uint64_t served_ = 0;
};

struct Rig {
  Shared shared;
  std::shared_ptr<shs::InputLink> link = std::make_shared<shs::InputLink>();
  bool clipboard = true, keysyms = false, portal = true;
  uint32_t devices = shs::kPortalKeyboard | shs::kPortalPointer;
  int connects = 0;
  std::mutex blockedMu;
  std::vector<bool> blocked;
  std::unique_ptr<shs::LinuxInput> input;

  Rig() {
    link->Publish(nullptr, 1280, 720, 2560, 1440);
    input = std::make_unique<shs::LinuxInput>(
        link,
        [this](const shs::InputLink::Snapshot&) {
          ++connects;
          shs::InputParts p;
          p.portal = portal;
          p.devices = devices;
          if (devices) p.backend = std::make_unique<FakeBackend>(&shared, keysyms);
          if (clipboard) p.clipboard = std::make_unique<FakeClipboard>(&shared);
          return p;
        },
        [this](bool b) {
          std::lock_guard<std::mutex> lock(blockedMu);
          blocked.push_back(b);
        });
  }
  Log Done() {
    input->Drain();
    return shared.Take();
  }
  std::vector<bool> Blocked() {
    std::lock_guard<std::mutex> lock(blockedMu);
    return blocked;
  }
};

constexpr uint32_t kShiftL = 0xffe1, kCtrlL = 0xffe3;

}  // namespace

TEST(LinuxInputPointerButtonsAndScroll) {
  Rig r;
  r.input->Pointer(640, 360, 0);
  r.input->Pointer(640, 360, 1);
  r.input->Pointer(1280, 0, 4);
  r.input->Scroll(0, 720, 0, 3);
  r.input->Scroll(320, 180, -2, 0);
  CHECK((r.Done() == Log{"move 0.500 0.500", "move 0.500 0.500", "button 272 down", "move 1.000 0.000",
                         "button 272 up", "button 273 down", "move 0.000 1.000", "scroll 0 3", "move 0.250 0.250",
                         "scroll -2 0"}));
  r.input->ReleaseAll();
  CHECK((r.Done() == Log{"button 273 up"}));
  r.input->ReleaseAll();
  CHECK(r.Done().empty());  // nothing held any more
}

TEST(LinuxInputKeysymsGoAsKeymapKeys) {
  Rig r;
  r.input->Key(kCtrlL, true);
  r.input->Key('c', true);
  r.input->Key('c', false);
  r.input->Key(kCtrlL, false);
  r.input->Key(0xff0d, true);  // Return
  r.input->Key(0xff0d, false);
  r.input->Key('c', false);  // never pressed: nothing
  // Not in the keymap and no keysym events (libei): nothing.
  r.input->Key(0x20ac, true);
  r.input->Key(0x20ac, false);
  CHECK((r.Done() == Log{"key 29 down", "key 46 down", "key 46 up", "key 29 up", "key 28 down", "key 28 up"}));
}

TEST(LinuxInputKeysymsTheKeymapLacksGoAsKeysymsOverDbus) {
  Rig r;
  r.keysyms = true;
  r.input->Key(0x20ac, true);
  r.input->Key(0x20ac, false);
  CHECK((r.Done() == Log{"keysym 0x20ac down", "keysym 0x20ac up"}));
}

TEST(LinuxInputReleaseAllLetsGoOfHeldKeys) {
  Rig r;
  r.input->Key(kShiftL, true);
  r.input->Key('a', true);
  r.input->Pointer(0, 0, 2);
  r.Done();
  r.input->ReleaseAll();
  Log l = r.Done();
  std::sort(l.begin(), l.end());
  CHECK((l == Log{"button 274 up", "key 30 up", "key 42 up"}));
}

TEST(LinuxInputTextKeysWithShiftAround) {
  Rig r;
  r.input->Text("a");
  r.input->Text("A");
  r.input->Text("\n");
  CHECK((r.Done() == Log{"key 30 down", "key 30 up", "key 42 down", "key 30 down", "key 30 up", "key 42 up",
                         "key 28 down", "key 28 up"}));
  // A Shift the client holds is released around an unshifted key.
  r.input->Key(kShiftL, true);
  r.input->Text("a");
  r.input->Text("A");
  r.input->Key(kShiftL, false);
  CHECK((r.Done() == Log{"key 42 down", "key 42 up", "key 30 down", "key 30 up", "key 42 down", "key 30 down",
                         "key 30 up", "key 42 up"}));
}

TEST(LinuxInputTextPastesARunOfWhatTheKeymapCannotType) {
  Rig r;
  // 你好 then a ZWJ family: one run, one paste, then "!" as keys, and a
  // pointer move after it waits behind the text.
  const std::string family = "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7";
  for (const char* c : {"\xE4\xBD\xA0", "\xE5\xA5\xBD", "\xF0\x9F\x91\xA8", "\xE2\x80\x8D", "\xF0\x9F\x91\xA9",
                        "\xE2\x80\x8D", "\xF0\x9F\x91\xA7"}) {
    r.input->Text(c);
  }
  r.input->Text("!");
  r.input->Pointer(0, 0, 0);
  CHECK((r.Done() == Log{"paste \xE4\xBD\xA0\xE5\xA5\xBD" + family, "key 29 down", "key 47 down", "key 47 up",
                         "key 29 up", "served", "restore", "key 42 down", "key 2 down", "key 2 up", "key 42 up",
                         "move 0.000 0.000"}));
  CHECK(r.input->dropped() == 0);
}

TEST(LinuxInputTextKeysymsWithoutAClipboardThenDropped) {
  Rig r;
  r.clipboard = false;
  r.keysyms = true;
  r.input->Text("\xC3\xB1");  // ñ
  CHECK((r.Done() == Log{"keysym 0xf1 down", "keysym 0xf1 up"}));
  Rig n;
  n.clipboard = false;
  n.input->Text("\xE4\xBD\xA0");
  n.input->Text("a");
  CHECK((n.Done() == Log{"key 30 down", "key 30 up"}));
  CHECK(n.input->dropped() == 1);
}

TEST(LinuxInputClipboardGoesToThePortalClipboard) {
  Rig r;
  r.input->Clipboard("nonce-A");
  CHECK((r.Done() == Log{"clipboard nonce-A"}));
}

TEST(LinuxInputANewCaptureReconnects) {
  Rig r;
  r.input->Key('a', true);
  r.Done();
  CHECK(r.connects == 1);
  r.link->Publish(nullptr, 640, 360, 640, 360);
  r.input->Pointer(320, 0, 0);
  // The old backend lets go of its key first.
  CHECK((r.Done() == Log{"key 30 up", "move 0.500 0.000"}));
  CHECK(r.connects == 2);
}

TEST(LinuxInputBlockedWithoutDevicesAndWhenEisRevokes) {
  Rig r;
  r.devices = 0;  // the portal granted the screen only
  r.input->Pointer(0, 0, 0);
  r.Done();
  CHECK((r.Blocked() == std::vector<bool>{true}));
  Rig e;
  {
    std::lock_guard<std::mutex> lock(e.shared.mu);
    e.shared.eis = shs::EisState::kReady;
  }
  e.input->Pointer(0, 0, 0);
  e.Done();
  CHECK(e.Blocked().empty());
  {
    std::lock_guard<std::mutex> lock(e.shared.mu);
    e.shared.eis = shs::EisState::kRevoked;
  }
  // Seen within the periodic check, without any input.
  for (int i = 0; i < 100 && e.Blocked().empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK((e.Blocked() == std::vector<bool>{true}));
  {
    std::lock_guard<std::mutex> lock(e.shared.mu);
    e.shared.eis = shs::EisState::kReady;
  }
  e.input->Pointer(1, 1, 0);
  e.Done();
  CHECK((e.Blocked() == std::vector<bool>{true, false}));
  // Synthetic frames (no portal): nothing is reported.
  Rig s;
  s.portal = false;
  s.devices = 0;
  s.input->Pointer(0, 0, 0);
  s.Done();
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(s.Blocked().empty());
}

TEST(PortalNotifyBackendCallsRemoteDesktop) {
  shs_test::PrivateBus bus;
  if (bus.address().empty()) {
    std::fprintf(stderr, "  portal Notify*: no dbus-daemon, skipped\n");
    return;
  }
  shs_test::FakeService portal(bus.address(), {"org.freedesktop.portal.Desktop"});
  CHECK(portal.ok());
  if (!portal.ok()) return;
  portal.Add("/org/freedesktop/portal/desktop",
             "<interface name='org.freedesktop.portal.RemoteDesktop'>"
             "<method name='NotifyPointerMotionAbsolute'><arg type='o'/><arg type='a{sv}'/><arg type='u'/>"
             "<arg type='d'/><arg type='d'/></method>"
             "<method name='NotifyPointerButton'><arg type='o'/><arg type='a{sv}'/><arg type='i'/><arg type='u'/></method>"
             "<method name='NotifyPointerAxisDiscrete'><arg type='o'/><arg type='a{sv}'/><arg type='u'/><arg type='i'/></method>"
             "<method name='NotifyKeyboardKeycode'><arg type='o'/><arg type='a{sv}'/><arg type='i'/><arg type='u'/></method>"
             "<method name='NotifyKeyboardKeysym'><arg type='o'/><arg type='a{sv}'/><arg type='i'/><arg type='u'/></method>"
             "</interface>");
  std::mutex mu;
  Log calls;
  for (const char* m : {"NotifyPointerMotionAbsolute", "NotifyPointerButton", "NotifyPointerAxisDiscrete",
                        "NotifyKeyboardKeycode", "NotifyKeyboardKeysym"}) {
    portal.SetMethod(std::string("org.freedesktop.portal.RemoteDesktop.") + m,
                     [&, m](const std::string&, GVariant* params) -> GVariant* {
                       gchar* text = g_variant_print(params, FALSE);
                       std::lock_guard<std::mutex> lock(mu);
                       calls.push_back(std::string(m) + " " + text);
                       g_free(text);
                       return nullptr;
                     });
  }
  portal.Run();
  GDBusConnection* client = g_dbus_connection_new_for_address_sync(
      bus.address().c_str(),
      static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, nullptr, nullptr);
  CHECK(client != nullptr);
  if (!client) return;
  const std::string session = "/org/freedesktop/portal/desktop/session/1_9/s1";
  {
    auto b = shs::MakePortalNotifyBackend(client, session, 57, 2560, 1440, shs::XkbKeymap::FromNames("us"));
    CHECK(b != nullptr && std::string(b->name()) == "portal" && b->keysyms() && b->keymap());
    if (!b) {
      g_object_unref(client);
      return;
    }
    b->MoveTo(0.5, 0.25);
    b->MoveTo(1.0, 1.0);  // stays on the stream
    b->Button(shs::kBtnLeft, true);
    b->Scroll(0, -3);
    b->Scroll(2, 0);
    b->Key(30, false);
    b->Keysym(0x01004F60, true);
  }  // flushed on destruction
  for (int i = 0; i < 200; ++i) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (calls.size() >= 7) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const std::string o = "objectpath '" + session + "', @a{sv} {}, ";
  std::lock_guard<std::mutex> lock(mu);
  CHECK((calls == Log{"NotifyPointerMotionAbsolute (" + o + "uint32 57, 1280.0, 360.0)",
                      "NotifyPointerMotionAbsolute (" + o + "uint32 57, 2559.0, 1439.0)",
                      "NotifyPointerButton (" + o + "272, uint32 1)",
                      "NotifyPointerAxisDiscrete (" + o + "uint32 0, -3)",
                      "NotifyPointerAxisDiscrete (" + o + "uint32 1, 2)",
                      "NotifyKeyboardKeycode (" + o + "30, uint32 0)",
                      "NotifyKeyboardKeysym (" + o + "16797536, uint32 1)"}));
  if (calls.size() != 7) {
    for (const std::string& c : calls) std::fprintf(stderr, "  %s\n", c.c_str());
  }
  g_object_unref(client);
}
