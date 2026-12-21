// DesktopState and InputBlocked on Linux: the rules, the transitions, and
// DesktopMonitor against fake logind and screen saver services on a
// private bus (skipped without dbus-daemon).
#include <gio/gio.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include "check.h"
#include "fake_bus.h"
#include "screen_host/desktop_state_linux.h"

namespace {

using shs::DesktopState;
using shs::EisState;

constexpr const char* kSession = "/org/freedesktop/login1/session/_32";
constexpr const char* kTty = "/org/freedesktop/login1/session/_37";
constexpr const char* kUser = "/org/freedesktop/login1/user/_1000";

const char* kManagerXml =
    "<interface name='org.freedesktop.login1.Manager'>"
    "<method name='GetSessionByPID'><arg type='u' direction='in'/><arg type='o' direction='out'/></method>"
    "<method name='GetUser'><arg type='u' direction='in'/><arg type='o' direction='out'/></method>"
    "</interface>";
const char* kSessionXml =
    "<interface name='org.freedesktop.login1.Session'>"
    "<property name='Type' type='s' access='read'/><property name='LockedHint' type='b' access='read'/>"
    "</interface>";
const char* kUserXml =
    "<interface name='org.freedesktop.login1.User'><property name='Display' type='(so)' access='read'/></interface>";
const char* kSaverXml =
    "<interface name='org.freedesktop.ScreenSaver'>"
    "<method name='GetActive'><arg type='b' direction='out'/></method>"
    "<signal name='ActiveChanged'><arg type='b'/></signal></interface>";

template <typename F>
bool WaitFor(F f, int ms = 2000) {
  for (int i = 0; i < ms / 5; ++i) {
    if (f()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return f();
}

}  // namespace

TEST(DesktopLockedByLogindOrTheScreenSaver) {
  CHECK(shs::DesktopFromLinux(false, false) == DesktopState::kActive);
  CHECK(shs::DesktopFromLinux(true, false) == DesktopState::kLocked);
  CHECK(shs::DesktopFromLinux(false, true) == DesktopState::kLocked);
  CHECK(shs::DesktopFromLinux(true, true) == DesktopState::kLocked);
}

TEST(DesktopTrackerReportsChangesOnly) {
  shs::DesktopTracker t;
  CHECK(t.SetLockedHint(false) == std::optional<DesktopState>(DesktopState::kActive));  // the first
  CHECK(!t.SetLockedHint(false));
  CHECK(t.SetLockedHint(true) == std::optional<DesktopState>(DesktopState::kLocked));
  CHECK(!t.SetScreenSaverActive(true));  // still locked
  CHECK(!t.SetLockedHint(false));        // the screen saver still is
  CHECK(t.SetScreenSaverActive(false) == std::optional<DesktopState>(DesktopState::kActive));
  CHECK(t.state() == DesktopState::kActive);
}

TEST(InputBlockedWithoutDevicesOrWhenEisRevokes) {
  const uint32_t kb = shs::kPortalKeyboard, ptr = shs::kPortalPointer;
  CHECK(shs::InputBlockedFrom(0, EisState::kNone));                      // screen only
  CHECK(shs::InputBlockedFrom(shs::kPortalTouchscreen, EisState::kNone));
  CHECK(!shs::InputBlockedFrom(kb | ptr, EisState::kNone));
  CHECK(!shs::InputBlockedFrom(ptr, EisState::kWaiting));
  CHECK(!shs::InputBlockedFrom(kb | ptr, EisState::kReady));
  CHECK(shs::InputBlockedFrom(kb | ptr, EisState::kRevoked));
  shs::InputBlockedTracker t;
  CHECK(!t.Update(kb | ptr, EisState::kWaiting));  // starts unblocked: nothing to say
  CHECK(!t.Update(kb | ptr, EisState::kReady));
  CHECK(t.Update(kb | ptr, EisState::kRevoked) == std::optional<bool>(true));
  CHECK(!t.Update(kb | ptr, EisState::kRevoked));
  CHECK(t.Update(kb | ptr, EisState::kReady) == std::optional<bool>(false));
  CHECK(t.Update(0, EisState::kNone) == std::optional<bool>(true));
  CHECK(t.blocked());
}

TEST(DesktopMonitorFollowsLogindAndTheScreenSaver) {
  shs_test::PrivateBus bus;
  if (bus.address().empty()) {
    std::fprintf(stderr, "  DesktopMonitor: no dbus-daemon, skipped\n");
    return;
  }
  shs_test::FakeService fake(bus.address(), {"org.freedesktop.login1", "org.freedesktop.ScreenSaver"});
  CHECK(fake.ok());
  if (!fake.ok()) return;
  fake.Add("/org/freedesktop/login1", kManagerXml);
  fake.Add(kSession, kSessionXml);
  fake.Add(kTty, kSessionXml);
  fake.Add(kUser, kUserXml);
  fake.Add("/org/freedesktop/ScreenSaver", kSaverXml);
  fake.Run();
  // The process runs in an SSH (tty) session: the user's display session
  // is the one to watch.
  fake.SetMethod("org.freedesktop.login1.Manager.GetSessionByPID",
                 [](const std::string&, GVariant*) { return g_variant_new("(o)", kTty); });
  fake.SetMethod("org.freedesktop.login1.Manager.GetUser",
                 [](const std::string&, GVariant*) { return g_variant_new("(o)", kUser); });
  fake.SetProperty(kTty, "org.freedesktop.login1.Session", "Type", g_variant_new_string("tty"));
  fake.SetProperty(kTty, "org.freedesktop.login1.Session", "LockedHint", g_variant_new_boolean(FALSE));
  fake.SetProperty(kSession, "org.freedesktop.login1.Session", "Type", g_variant_new_string("wayland"));
  fake.SetProperty(kSession, "org.freedesktop.login1.Session", "LockedHint", g_variant_new_boolean(TRUE));
  fake.SetProperty(kUser, "org.freedesktop.login1.User", "Display", g_variant_new("(so)", "32", kSession));
  std::atomic<bool> saverActive{false};
  fake.SetMethod("org.freedesktop.ScreenSaver.GetActive",
                 [&](const std::string&, GVariant*) { return g_variant_new("(b)", saverActive.load()); });

  std::mutex mu;
  std::vector<DesktopState> seen;
  shs::DesktopMonitor::Options o;
  o.systemBus = o.sessionBus = bus.address();
  o.pid = 4242;
  o.uid = 1000;
  auto monitor = shs::DesktopMonitor::Start(o, [&](DesktopState s) {
    std::lock_guard<std::mutex> lock(mu);
    seen.push_back(s);
  });
  CHECK(monitor != nullptr);
  if (!monitor) return;
  CHECK(monitor->sessionPath() == kSession);
  CHECK(monitor->state() == DesktopState::kLocked);  // LockedHint at start
  auto count = [&] {
    std::lock_guard<std::mutex> lock(mu);
    return seen.size();
  };
  fake.Change(kSession, "org.freedesktop.login1.Session", "LockedHint", g_variant_new_boolean(FALSE));
  CHECK(WaitFor([&] { return count() >= 1; }));
  CHECK(monitor->state() == DesktopState::kActive);
  // Another session's lock is not ours.
  fake.Change(kTty, "org.freedesktop.login1.Session", "LockedHint", g_variant_new_boolean(TRUE));
  fake.Emit("/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "ActiveChanged",
            g_variant_new("(b)", TRUE));
  CHECK(WaitFor([&] { return count() >= 2; }));
  CHECK(monitor->state() == DesktopState::kLocked);
  fake.Emit("/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "ActiveChanged",
            g_variant_new("(b)", FALSE));
  CHECK(WaitFor([&] { return count() >= 3; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  std::lock_guard<std::mutex> lock(mu);
  CHECK((seen == std::vector<DesktopState>{DesktopState::kActive, DesktopState::kLocked, DesktopState::kActive}));
}

TEST(DesktopMonitorWithoutLogindIsActive) {
  shs_test::PrivateBus bus;
  if (bus.address().empty()) return;
  shs::DesktopMonitor::Options o;
  o.systemBus = o.sessionBus = bus.address();
  auto monitor = shs::DesktopMonitor::Start(o, nullptr);
  CHECK(monitor != nullptr);
  if (!monitor) return;
  CHECK(monitor->sessionPath().empty());
  CHECK(monitor->state() == DesktopState::kActive);
}
