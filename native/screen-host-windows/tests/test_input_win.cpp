// InputInjector with a capturing sink: no event reaches the desktop.
#include <windows.h>

#include <vector>

#include "check.h"
#include "screen_host/input_win.h"

namespace {

struct Capture {
  std::vector<INPUT> events;
  UINT accept = 1;  // 0 = refuse everything
  shs::InputInjector::Sink sink() {
    return [this](std::vector<INPUT>& in) -> UINT {
      events.insert(events.end(), in.begin(), in.end());
      return accept ? static_cast<UINT>(in.size()) : 0;
    };
  }
};

shs::DisplayGeometry Primary() { return {0, 0, 2560, 1440, 0, 0, 2560, 1440}; }

TEST(InjectorPointerMovesAndButtons) {
  Capture c;
  shs::InputInjector in(c.sink());
  in.SetGeometry(Primary(), 1280, 720);
  in.Pointer(0, 0, 0);
  CHECK(c.events.size() == 1);
  CHECK(c.events[0].type == INPUT_MOUSE);
  CHECK(c.events[0].mi.dwFlags == (MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK));
  CHECK(c.events[0].mi.dx == 0 && c.events[0].mi.dy == 0);
  c.events.clear();
  in.Pointer(1279, 719, 1);  // move, left down
  CHECK(c.events.size() == 2);
  if (c.events.size() == 2) {
    CHECK(c.events[0].mi.dx == 65535 && c.events[0].mi.dy == 65535);
    CHECK(c.events[1].mi.dwFlags == MOUSEEVENTF_LEFTDOWN);
  }
  c.events.clear();
  in.Pointer(1279, 719, 4 | 2);  // left up, middle down, right down
  CHECK(c.events.size() == 4);
  if (c.events.size() == 4) {
    CHECK(c.events[1].mi.dwFlags == MOUSEEVENTF_LEFTUP);
    CHECK(c.events[2].mi.dwFlags == MOUSEEVENTF_MIDDLEDOWN);
    CHECK(c.events[3].mi.dwFlags == MOUSEEVENTF_RIGHTDOWN);
  }
  c.events.clear();
  in.ReleaseAll();
  CHECK(c.events.size() == 2);
  if (c.events.size() == 2) {
    CHECK(c.events[0].mi.dwFlags == MOUSEEVENTF_MIDDLEUP);
    CHECK(c.events[1].mi.dwFlags == MOUSEEVENTF_RIGHTUP);
  }
}

TEST(InjectorScroll) {
  Capture c;
  shs::InputInjector in(c.sink());
  in.SetGeometry(Primary(), 2560, 1440);
  in.Scroll(10, 10, 1, -2);
  // Move, vertical, horizontal.
  CHECK(c.events.size() == 3);
  if (c.events.size() == 3) {
    CHECK(c.events[1].mi.dwFlags == MOUSEEVENTF_WHEEL && static_cast<int>(c.events[1].mi.mouseData) == 240);
    CHECK(c.events[2].mi.dwFlags == MOUSEEVENTF_HWHEEL && static_cast<int>(c.events[2].mi.mouseData) == 120);
  }
  c.events.clear();
  in.Scroll(10, 10, 0, 3);
  CHECK(c.events.size() == 2);
  if (c.events.size() == 2) CHECK(static_cast<int>(c.events[1].mi.mouseData) == -360);
}

TEST(InjectorKeys) {
  Capture c;
  shs::InputInjector in(c.sink());
  in.Key(0xff51, true);  // Left, extended
  CHECK(c.events.size() == 1);
  CHECK(c.events[0].type == INPUT_KEYBOARD);
  CHECK(c.events[0].ki.wScan == 0x4B && c.events[0].ki.wVk == 0);
  CHECK(c.events[0].ki.dwFlags == (KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY));
  in.Key(0xff51, false);
  CHECK(c.events[1].ki.dwFlags == (KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP));
  c.events.clear();
  in.Key(0x01000000 + 0x1F600, true);  // a character outside the BMP: two units down
  CHECK(c.events.size() == 2);
  if (c.events.size() == 2) {
    CHECK(c.events[0].ki.dwFlags == KEYEVENTF_UNICODE && c.events[0].ki.wScan == 0xD83D);
    CHECK(c.events[1].ki.wScan == 0xDE00);
  }
  c.events.clear();
  in.Key(0x01000000 + 0x1F600, false);
  CHECK(c.events.size() == 2 && c.events[0].ki.dwFlags == (KEYEVENTF_UNICODE | KEYEVENTF_KEYUP));
  c.events.clear();
  in.Key(0xfe50, true);  // nothing to type
  CHECK(c.events.empty());
  // Held keys are released at the end.
  in.Key(0xffe3, true);
  in.Key('c', true);
  c.events.clear();
  in.ReleaseAll();
  CHECK(c.events.size() == 2);
  if (c.events.size() == 2) {
    CHECK(c.events[0].ki.wScan == 0x2E && (c.events[0].ki.dwFlags & KEYEVENTF_KEYUP));
    CHECK(c.events[1].ki.wScan == 0x1D && (c.events[1].ki.dwFlags & KEYEVENTF_KEYUP));
  }
}

TEST(InjectorText) {
  Capture c;
  shs::InputInjector in(c.sink());
  in.Text("hi\n");
  // h down, h up, i down, i up as Unicode; Return down/up as a scan code.
  CHECK(c.events.size() == 6);
  if (c.events.size() == 6) {
    CHECK(c.events[0].ki.dwFlags == KEYEVENTF_UNICODE && c.events[0].ki.wScan == u'h');
    CHECK(c.events[1].ki.dwFlags == (KEYEVENTF_UNICODE | KEYEVENTF_KEYUP) && c.events[1].ki.wScan == u'h');
    CHECK(c.events[2].ki.wScan == u'i');
    CHECK(c.events[4].ki.dwFlags == KEYEVENTF_SCANCODE && c.events[4].ki.wScan == 0x1C);
    CHECK(c.events[5].ki.dwFlags == (KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP));
  }
}

TEST(InjectorTextWaitsUntilTheProbeSeesEachKeyRead) {
  Capture c;
  bool down = false;
  shs::InputInjector in(c.sink(), [&]() -> std::optional<bool> { return down; });
  in.Text("ab");
  CHECK(c.events.size() == 1 && c.events[0].ki.wScan == u'a' && c.events[0].ki.dwFlags == KEYEVENTF_UNICODE);
  CHECK(!in.TextDone());
  down = true;  // the app read a down
  CHECK(!in.TextDone());
  CHECK(c.events.size() == 2 && (c.events[1].ki.dwFlags & KEYEVENTF_KEYUP));
  down = false;  // ... and a up
  CHECK(!in.TextDone());
  CHECK(c.events.size() == 3 && c.events[2].ki.wScan == u'b');
  in.ReleaseAll();  // the owed up goes, the rest is dropped
  CHECK(c.events.size() == 4 && c.events[3].ki.wScan == u'b' && (c.events[3].ki.dwFlags & KEYEVENTF_KEYUP));
  CHECK(in.TextDone());
}

TEST(InjectorReportsRefusal) {
  Capture c;
  c.accept = 0;
  shs::InputInjector in(c.sink());
  in.Key('a', true);
  CHECK(!in.lastAccepted());
  c.accept = 1;
  in.Key('a', false);
  CHECK(in.lastAccepted());
}

}  // namespace
