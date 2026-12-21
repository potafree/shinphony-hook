// The portal clipboard's logic without D-Bus: text types, selection fds, the
// echo guard, a client's text, another app's text, and a paste's save and
// restore.
#include <fcntl.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "check.h"
#include "fake_bus.h"
#include "screen_host/clipboard_linux.h"

namespace {

struct Rig {
  int owns = 0;
  std::vector<std::string> toClient;
  shs::ClipboardCore core{[this] { ++owns; }, [this](std::string t) { toClient.push_back(std::move(t)); }};
};

}  // namespace

TEST(ClipboardTextMimeTypes) {
  CHECK(!shs::TextMimeTypes().empty() && shs::TextMimeTypes().front() == "text/plain;charset=utf-8");
  CHECK(shs::PickTextMime({"image/png", "text/plain", "text/plain;charset=utf-8"}) == "text/plain;charset=utf-8");
  CHECK(shs::PickTextMime({"STRING", "UTF8_STRING"}) == "UTF8_STRING");
  CHECK(shs::PickTextMime({"text/html", "text/plain"}) == "text/plain");
  CHECK(shs::PickTextMime({"image/png", "text/uri-list"}).empty());
  CHECK(shs::PickTextMime({}).empty());
}

TEST(ClipboardSelectionFds) {
  int p[2];
  CHECK(pipe(p) == 0);
  CHECK(shs::WriteSelectionFd(p[1], "hello \xE4\xBD\xA0", 1000));
  close(p[1]);
  CHECK(shs::ReadSelectionFd(p[0], 1024, 1000) == std::optional<std::string>("hello \xE4\xBD\xA0"));
  close(p[0]);
  // More than the limit: nothing.
  CHECK(pipe(p) == 0);
  CHECK(shs::WriteSelectionFd(p[1], std::string(100, 'x'), 1000));
  close(p[1]);
  CHECK(!shs::ReadSelectionFd(p[0], 99, 1000));
  close(p[0]);
  // A writer that never closes: the timeout.
  CHECK(pipe(p) == 0);
  CHECK(!shs::ReadSelectionFd(p[0], 1024, 50));
  close(p[0]);
  close(p[1]);
}

TEST(ClipboardGuardSuppressesEchoes) {
  shs::ClipboardGuard g;
  g.NoteOurs("from the phone", 0);
  CHECK(!g.ShouldForward("from the phone", 1'000));  // a clipboard manager took it over
  CHECK(g.ShouldForward("copied in an app", 2'000));
  CHECK(!g.ShouldForward("copied in an app", 3'000));  // never twice in a row
  CHECK(!g.ShouldForward("", 4'000));
  // Long after: the client's own text coming back is still not news while it
  // is the last the client has...
  shs::ClipboardGuard h;
  h.NoteOurs("abc", 0);
  CHECK(!h.ShouldForward("abc", shs::ClipboardGuard::kOursMicros + 1));
  // ...but copied again after something else, it is.
  CHECK(h.ShouldForward("xyz", shs::ClipboardGuard::kOursMicros + 2));
  CHECK(h.ShouldForward("abc", shs::ClipboardGuard::kOursMicros + 3));
}

TEST(ClipboardClientTextIsOfferedAndNotEchoed) {
  Rig r;
  r.core.SetFromClient("nonce-A \xF0\x9F\x91\x8B", 0);
  CHECK(r.owns == 1);
  CHECK(r.core.Offer() == "nonce-A \xF0\x9F\x91\x8B");
  CHECK(r.core.known() == std::optional<std::string>("nonce-A \xF0\x9F\x91\x8B"));
  r.core.Served();
  CHECK(r.core.served() == 1);
  r.core.ReadFromOther("nonce-A \xF0\x9F\x91\x8B", 100'000);  // Klipper re-owns it
  CHECK(r.toClient.empty());
  r.core.ReadFromOther("nonce-B", 200'000);  // the user copies on the host
  CHECK((r.toClient == std::vector<std::string>{"nonce-B"}));
  r.core.ReadFromOther("nonce-B", 300'000);
  CHECK(r.toClient.size() == 1);
  CHECK(r.core.known() == std::optional<std::string>("nonce-B"));
}

TEST(ClipboardPasteRestoresWhatWasThere) {
  Rig r;
  r.core.ReadFromOther("before", 0);
  CHECK(r.toClient.size() == 1);
  r.core.BeginPaste("\xE4\xBD\xA0\xE5\xA5\xBD", 1'000);
  CHECK(r.owns == 1 && r.core.Offer() == "\xE4\xBD\xA0\xE5\xA5\xBD");
  r.core.EndPaste(2'000);
  r.core.Poll(2'000 + shs::ClipboardCore::kRestoreMicros - 1);
  CHECK(r.owns == 1);  // not yet
  // A second paste in a row keeps "before" for the restore.
  r.core.BeginPaste("\xF0\x9F\x91\x8B", 100'000);
  r.core.EndPaste(101'000);
  r.core.Poll(101'000 + shs::ClipboardCore::kRestoreMicros);
  CHECK(r.owns == 3 && r.core.Offer() == "before");
  CHECK(r.core.known() == std::optional<std::string>("before"));
  r.core.Poll(1'000'000);
  CHECK(r.owns == 3);  // once
  // None of it went to the client, also when a manager re-owns the texts.
  r.core.ReadFromOther("\xE4\xBD\xA0\xE5\xA5\xBD", 1'100'000);
  r.core.ReadFromOther("before", 1'200'000);
  CHECK(r.toClient.size() == 1);
}

TEST(ClipboardPasteWithNothingKnownLeavesTheRun) {
  Rig r;
  r.core.BeginPaste("x\xCC\x81", 0);
  r.core.EndPaste(10);
  r.core.Poll(1'000'000);
  CHECK(r.owns == 1 && r.core.Offer() == "x\xCC\x81");
}

TEST(ClipboardClientTextCancelsAPendingRestore) {
  Rig r;
  r.core.ReadFromOther("before", 0);
  r.core.BeginPaste("run", 1'000);
  r.core.EndPaste(2'000);
  r.core.SetFromClient("from the phone", 3'000);
  r.core.Poll(1'000'000);
  CHECK(r.core.Offer() == "from the phone" && r.owns == 2);
}

TEST(ClipboardAppCopyDuringAPasteIsWhatComesBack) {
  Rig r;
  r.core.ReadFromOther("before", 0);
  r.core.BeginPaste("run", 1'000);
  r.core.ReadFromOther("copied meanwhile", 2'000);
  r.core.EndPaste(3'000);
  r.core.Poll(1'000'000);
  CHECK(r.core.Offer() == "copied meanwhile");
  CHECK((r.toClient == std::vector<std::string>{"before", "copied meanwhile"}));
}

TEST(PortalClipboardStopsRightAfterItStarted) {
  // Its signal thread must end even when it never ran an iteration yet (a
  // GMainLoop quit before run would be lost and the destructor would hang).
  shs_test::PrivateBus bus;
  if (bus.address().empty()) return;
  shs_test::FakeService portal(bus.address(), {"org.freedesktop.portal.Desktop"});
  CHECK(portal.ok());
  for (int i = 0; i < 20; ++i) {
    auto c = shs::PortalClipboard::Start(portal.connection(), "/org/freedesktop/portal/desktop/session/1_2/t", nullptr);
    CHECK(c != nullptr);
  }
}
