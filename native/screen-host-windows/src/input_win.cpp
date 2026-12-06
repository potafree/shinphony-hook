#include "screen_host/input_win.h"

#include <algorithm>
#include <vector>

#include "screen_host/session.h"

namespace shs {

namespace {

INPUT Mouse(DWORD flags, int dx = 0, int dy = 0, int data = 0) {
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dx = dx;
  in.mi.dy = dy;
  in.mi.mouseData = static_cast<DWORD>(data);
  in.mi.dwFlags = flags;
  return in;
}

INPUT Unicode(char16_t unit, bool down) {
  INPUT in{};
  in.type = INPUT_KEYBOARD;
  in.ki.wScan = unit;
  in.ki.dwFlags = KEYEVENTF_UNICODE | (down ? 0 : KEYEVENTF_KEYUP);
  return in;
}

constexpr struct {
  uint8_t bit;
  DWORD down, up;
} kButtons[] = {
    {1, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP},
    {2, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP},
    {4, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP},
};

}  // namespace

InputInjector::InputInjector()
    : InputInjector([](std::vector<INPUT>& events) {
        return SendInput(static_cast<UINT>(events.size()), events.data(), sizeof(INPUT));
      }) {}

InputInjector::InputInjector(Sink sink) : sink_(std::move(sink)) {}

void InputInjector::SetGeometry(const DisplayGeometry& display, int videoW, int videoH) {
  display_ = display;
  videoW_ = videoW;
  videoH_ = videoH;
}

INPUT InputInjector::ScanInput(uint16_t scan, bool extended, bool down) {
  INPUT in{};
  in.type = INPUT_KEYBOARD;
  in.ki.wScan = scan;
  in.ki.dwFlags = KEYEVENTF_SCANCODE | (extended ? KEYEVENTF_EXTENDEDKEY : 0) | (down ? 0 : KEYEVENTF_KEYUP);
  return in;
}

void InputInjector::Move(int x, int y, std::vector<INPUT>& out) {
  const AbsolutePoint p = PointerToAbsolute(x, y, videoW_, videoH_, display_);
  out.push_back(Mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, p.x, p.y));
}

void InputInjector::Send(std::vector<INPUT>& events) {
  if (events.empty()) return;
  lastAccepted_ = sink_(events) == events.size();
}

void InputInjector::Pointer(int x, int y, uint8_t buttons) {
  std::vector<INPUT> events;
  Move(x, y, events);
  for (const auto& b : kButtons) {
    const bool was = (buttons_ & b.bit) != 0, is = (buttons & b.bit) != 0;
    if (was != is) events.push_back(Mouse(is ? b.down : b.up));
  }
  buttons_ = buttons & 7;
  Send(events);
}

void InputInjector::Scroll(int x, int y, int dx, int dy) {
  std::vector<INPUT> events;
  Move(x, y, events);
  if (dy) events.push_back(Mouse(MOUSEEVENTF_WHEEL, 0, 0, WheelDelta(dy)));
  if (dx) events.push_back(Mouse(MOUSEEVENTF_HWHEEL, 0, 0, HWheelDelta(dx)));
  Send(events);
}

void InputInjector::Key(uint32_t keysym, bool down) {
  const KeyAction a = MapKeysym(keysym);
  std::vector<INPUT> events;
  if (a.kind == KeyAction::kScan) {
    events.push_back(ScanInput(a.scan, a.extended, down));
    const auto key = std::make_pair(a.scan, a.extended);
    auto it = std::find(heldKeys_.begin(), heldKeys_.end(), key);
    if (down && it == heldKeys_.end()) heldKeys_.push_back(key);
    if (!down && it != heldKeys_.end()) heldKeys_.erase(it);
  } else if (a.kind == KeyAction::kUnicode) {
    for (char16_t u : a.text) events.push_back(Unicode(u, down));
  }
  Send(events);
}

void InputInjector::Text(const std::string& utf8) {
  for (const TextPiece& piece : SplitText(utf8)) {
    std::vector<INPUT> events;
    if (piece.isReturn) {
      events.push_back(ScanInput(0x1C, false, true));
      events.push_back(ScanInput(0x1C, false, false));
    } else {
      // Each unit down then up; a surrogate pair's units go in order, which
      // is how SendInput carries characters outside the BMP.
      for (char16_t u : piece.units) {
        events.push_back(Unicode(u, true));
        events.push_back(Unicode(u, false));
      }
    }
    Send(events);
  }
}

void InputInjector::ReleaseAll() {
  std::vector<INPUT> events;
  for (const auto& b : kButtons) {
    if (buttons_ & b.bit) events.push_back(Mouse(b.up));
  }
  buttons_ = 0;
  for (auto it = heldKeys_.rbegin(); it != heldKeys_.rend(); ++it) {
    events.push_back(ScanInput(it->first, it->second, false));
  }
  heldKeys_.clear();
  Send(events);
}

namespace {

// The integrity level RID of a token (SECURITY_MANDATORY_*_RID), or 0.
uint32_t TokenIntegrity(HANDLE token) {
  DWORD size = 0;
  GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
  std::vector<uint8_t> buf(size);
  if (!size || !GetTokenInformation(token, TokenIntegrityLevel, buf.data(), size, &size)) return 0;
  PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data())->Label.Sid;
  return *GetSidSubAuthority(sid, static_cast<DWORD>(*GetSidSubAuthorityCount(sid) - 1));
}

}  // namespace

bool ForegroundBlocksInjection() {
  static const uint32_t own = [] {
    HANDLE t = nullptr;
    uint32_t rid = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
      rid = TokenIntegrity(t);
      CloseHandle(t);
    }
    return rid;
  }();
  HWND fg = GetForegroundWindow();
  if (!fg) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(fg, &pid);
  if (!pid || pid == GetCurrentProcessId()) return false;
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) return false;  // nothing known about it: do not claim a block
  HANDLE token = nullptr;
  const bool readable = OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE;
  const uint32_t rid = readable ? TokenIntegrity(token) : 0;
  if (token) CloseHandle(token);
  CloseHandle(process);
  return InjectionBlocked(readable, rid, own);
}

bool SetClipboardText(const std::string& utf8) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (n < 0) return false;
  HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (static_cast<size_t>(n) + 1) * sizeof(wchar_t));
  if (!mem) return false;
  auto* dst = static_cast<wchar_t*>(GlobalLock(mem));
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), dst, n);
  dst[n] = L'\0';
  GlobalUnlock(mem);
  if (!OpenClipboard(nullptr)) {
    GlobalFree(mem);
    return false;
  }
  EmptyClipboard();
  const bool ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
  CloseClipboard();
  if (!ok) GlobalFree(mem);
  return ok;
}

}  // namespace shs
