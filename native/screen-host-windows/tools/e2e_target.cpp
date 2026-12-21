// The end-to-end target: a Win32 window for automated checks of the Windows
// host. It paints a frame counter that changes every frame (60 Hz), colour
// swatches of known values and click targets, has a plain-text Edit control,
// and records what reaches it (clicks, drags, scrolls, keys, the Edit's text,
// the clipboard) in a work folder: see e2e_record.h. It is the same contract
// as the Linux and macOS targets.
//
// Win32 and GDI only (Windows' own libraries); a test aid, not part of the
// host. Run it in the signed-in console session (tool/run_interactive.ps1).
#include <windows.h>
#include <windowsx.h>
#include <mmsystem.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "e2e_record.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "winmm.lib")

namespace {

using shs::e2e::Point;
using shs::e2e::PointerResult;

constexpr const char* kUsage =
    "usage: e2e_target --work-dir DIR [--windowed WxH] [--set-clipboard TEXT]\n"
    "  Fullscreen unless --windowed. Writes ready.json, lost, events.jsonl,\n"
    "  typed.txt and status.json to DIR (created when missing).\n";

struct Swatch {
  const char* rgb;
  uint8_t r, g, b;
};
constexpr Swatch kSwatches[] = {{"#ff0000", 255, 0, 0},   {"#00ff00", 0, 255, 0},     {"#0000ff", 0, 0, 255},
                                {"#ffffff", 255, 255, 255}, {"#000000", 0, 0, 0},     {"#808080", 128, 128, 128}};
constexpr int kSwatchSide = 96;
constexpr int kTargetInset = 40;
constexpr int kEditWidth = 420;
constexpr int kEditId = 100;

struct Layout {
  int w = 0, h = 0;
  Point tl, tr, bl, br, center, dragFrom, dragTo, textBox;
  int swatchX = 0, swatchY = 0;
};

Layout LayoutFor(int w, int h) {
  Layout l;
  l.w = w;
  l.h = h;
  l.tl = {kTargetInset, kTargetInset};
  l.tr = {w - kTargetInset - 1.0, kTargetInset};
  l.bl = {kTargetInset, h - kTargetInset - 1.0};
  l.br = {w - kTargetInset - 1.0, h - kTargetInset - 1.0};
  l.center = {w / 2.0, h / 2.0};
  l.dragFrom = {w * 0.25, h * 0.8};
  l.dragTo = {w * 0.75, h * 0.8};
  l.textBox = {w / 2.0, h * 0.65};
  const int n = static_cast<int>(std::size(kSwatches));
  l.swatchX = (w - n * kSwatchSide) / 2;
  l.swatchY = kTargetInset * 3;
  return l;
}

struct App {
  shs::e2e::Recorder* rec = nullptr;
  HWND window = nullptr;
  HWND edit = nullptr;
  HFONT counterFont = nullptr;
  HFONT editFont = nullptr;
  shs::e2e::PointerTracker pointer;
  std::set<std::string> heldMods;
  std::string mode = "fullscreen";
  std::string setClipboard;
  bool ready = false;
  int wheelV = 0, wheelH = 0;  // wheel delta not yet a whole notch
};

std::string ToUtf8(const wchar_t* w, int n) {
  if (n <= 0) return {};
  const int len = WideCharToMultiByte(CP_UTF8, 0, w, n, nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<size_t>(len), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, n, out.data(), len, nullptr, nullptr);
  return out;
}

std::wstring ToWide(const std::string& s) {
  if (s.empty()) return {};
  const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring out(static_cast<size_t>(len), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
  return out;
}

int64_t NowUs() {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return static_cast<int64_t>(c.QuadPart * 1000000 / f.QuadPart);
}

App* g_app = nullptr;

// --- keys ---------------------------------------------------------------

// The modifier key's name (the X11 names the other targets record), or "".
std::string ModifierName(WPARAM vk, LPARAM lp) {
  const bool ext = (lp & (1 << 24)) != 0;
  const UINT scan = (lp >> 16) & 0xff;
  switch (vk) {
    case VK_SHIFT: return scan == 0x36 ? "Shift_R" : "Shift_L";
    case VK_LSHIFT: return "Shift_L";
    case VK_RSHIFT: return "Shift_R";
    case VK_CONTROL: return ext ? "Control_R" : "Control_L";
    case VK_LCONTROL: return "Control_L";
    case VK_RCONTROL: return "Control_R";
    case VK_MENU: return ext ? "Alt_R" : "Alt_L";
    case VK_LMENU: return "Alt_L";
    case VK_RMENU: return "Alt_R";
    case VK_LWIN: return "Super_L";
    case VK_RWIN: return "Super_R";
    default: return "";
  }
}

bool Down(int vk) { return (GetKeyState(vk) & 0x8000) != 0; }

std::string KeyName(WPARAM vk) {
  if (vk >= 'A' && vk <= 'Z') {
    // With Control, the key's own name ("Control+c"); else the shifted letter.
    const bool upper = !Down(VK_CONTROL) && (Down(VK_SHIFT) != ((GetKeyState(VK_CAPITAL) & 1) != 0));
    return std::string(1, static_cast<char>(upper ? vk : vk - 'A' + 'a'));
  }
  if (vk >= '0' && vk <= '9') return std::string(1, static_cast<char>(vk));
  if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
  switch (vk) {
    case VK_RETURN: return "Return";
    case VK_ESCAPE: return "Escape";
    case VK_BACK: return "BackSpace";
    case VK_TAB: return "Tab";
    case VK_SPACE: return "space";
    case VK_DELETE: return "Delete";
    case VK_INSERT: return "Insert";
    case VK_LEFT: return "Left";
    case VK_RIGHT: return "Right";
    case VK_UP: return "Up";
    case VK_DOWN: return "Down";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "Page_Up";
    case VK_NEXT: return "Page_Down";
    default: break;
  }
  char b[16];
  std::snprintf(b, sizeof b, "vk0x%02x", static_cast<unsigned>(vk));
  return b;
}

void OnKey(App* app, const MSG& m) {
  const bool down = m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN;
  const WPARAM vk = m.wParam;
  if (vk == VK_PACKET) return;  // injected Unicode text: the Edit's text records it
  const std::string mod = ModifierName(vk, m.lParam);
  if (!down) {
    if (!mod.empty()) {
      app->heldMods.erase(mod);
      // Left and right keys of one kind may report as the generic VK on release.
      if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) {
        const std::string kind = vk == VK_SHIFT ? "Shift" : vk == VK_CONTROL ? "Control" : "Alt";
        app->heldMods.erase(kind + "_L");
        app->heldMods.erase(kind + "_R");
      }
    }
    return;
  }
  if ((m.lParam & (1 << 30)) != 0) return;  // auto-repeat
  std::string name;
  if (!mod.empty()) {
    app->heldMods.insert(mod);
    name = mod;
  } else {
    if (Down(VK_CONTROL)) name += "Control+";
    if (Down(VK_MENU)) name += "Alt+";
    if (Down(VK_LWIN) || Down(VK_RWIN)) name += "Super+";
    name += KeyName(vk);
  }
  app->rec->Key(NowUs(), name, std::vector<std::string>(app->heldMods.begin(), app->heldMods.end()));
}

// --- the window ---------------------------------------------------------

void WriteReady(App* app) {
  RECT rc;
  GetClientRect(app->window, &rc);
  const Layout l = LayoutFor(rc.right, rc.bottom);
  POINT origin{0, 0};
  ClientToScreen(app->window, &origin);
  shs::e2e::ReadyInfo i;
  i.pid = static_cast<int64_t>(GetCurrentProcessId());
  i.mode = app->mode;
  MONITORINFO mi{};
  mi.cbSize = sizeof mi;
  if (GetMonitorInfoW(MonitorFromWindow(app->window, MONITOR_DEFAULTTONEAREST), &mi)) {
    i.displayW = mi.rcMonitor.right - mi.rcMonitor.left;
    i.displayH = mi.rcMonitor.bottom - mi.rcMonitor.top;
  }
  i.scale = GetDpiForWindow(app->window) / 96.0;
  i.windowX = origin.x;
  i.windowY = origin.y;
  i.windowW = rc.right;
  i.windowH = rc.bottom;
  i.tl = l.tl, i.tr = l.tr, i.bl = l.bl, i.br = l.br, i.center = l.center;
  i.dragFrom = l.dragFrom, i.dragTo = l.dragTo, i.textBox = l.textBox;
  int k = 0;
  for (const Swatch& s : kSwatches) {
    i.swatches.push_back({s.rgb, l.swatchX + k * kSwatchSide, l.swatchY, kSwatchSide, kSwatchSide});
    ++k;
  }
  app->rec->Ready(i);
  if (!app->setClipboard.empty()) {
    const std::wstring w = ToWide(app->setClipboard);
    if (OpenClipboard(app->window)) {
      EmptyClipboard();
      HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
      if (g) {
        void* p = GlobalLock(g);
        std::memcpy(p, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(g);
        if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
      }
      CloseClipboard();
    }
  }
}

void FillRgb(HDC dc, const RECT& r, uint8_t red, uint8_t green, uint8_t blue) {
  HBRUSH b = CreateSolidBrush(RGB(red, green, blue));
  FillRect(dc, &r, b);
  DeleteObject(b);
}

void Cross(HDC dc, Point p) {
  HPEN pen = CreatePen(PS_SOLID, 2, RGB(255, 128, 0));
  HGDIOBJ old = SelectObject(dc, pen);
  const int x = static_cast<int>(p.x), y = static_cast<int>(p.y);
  MoveToEx(dc, x - 16, y, nullptr);
  LineTo(dc, x + 17, y);
  MoveToEx(dc, x, y - 16, nullptr);
  LineTo(dc, x, y + 17);
  SelectObject(dc, old);
  DeleteObject(pen);
}

void Paint(App* app, HDC hdc, int w, int h) {
  const Layout l = LayoutFor(w, h);
  HDC dc = CreateCompatibleDC(hdc);
  HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
  HGDIOBJ oldBmp = SelectObject(dc, bmp);
  app->rec->Frame();
  const uint64_t f = app->rec->frames();

  FillRgb(dc, RECT{0, 0, w, h}, 31, 31, 41);
  int k = 0;
  for (const Swatch& s : kSwatches) {
    const int x = l.swatchX + k * kSwatchSide;
    FillRgb(dc, RECT{x, l.swatchY, x + kSwatchSide, l.swatchY + kSwatchSide}, s.r, s.g, s.b);
    ++k;
  }
  for (Point p : {l.tl, l.tr, l.bl, l.br, l.center}) Cross(dc, p);
  HPEN pen = CreatePen(PS_SOLID, 4, RGB(102, 102, 128));
  HGDIOBJ oldPen = SelectObject(dc, pen);
  MoveToEx(dc, static_cast<int>(l.dragFrom.x), static_cast<int>(l.dragFrom.y), nullptr);
  LineTo(dc, static_cast<int>(l.dragTo.x), static_cast<int>(l.dragTo.y));
  SelectObject(dc, oldPen);
  DeleteObject(pen);

  // The counter, and a bar that moves every frame.
  char text[64];
  std::snprintf(text, sizeof text, "frame %llu", static_cast<unsigned long long>(f));
  HGDIOBJ oldFont = SelectObject(dc, app->counterFont);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(255, 255, 255));
  TextOutA(dc, static_cast<int>(l.w / 2.0 - 160), static_cast<int>(l.h * 0.45) - 40, text,
           static_cast<int>(std::strlen(text)));
  SelectObject(dc, oldFont);
  const double span = std::max(1, l.w - 2 * kTargetInset - 40);
  const int bx = kTargetInset + static_cast<int>(static_cast<double>(f % 120) / 120 * span);
  FillRgb(dc, RECT{bx, static_cast<int>(l.h * 0.5), bx + 40, static_cast<int>(l.h * 0.5) + 16}, 0, 204, 255);

  BitBlt(hdc, 0, 0, w, h, dc, 0, 0, SRCCOPY);
  SelectObject(dc, oldBmp);
  DeleteObject(bmp);
  DeleteDC(dc);
}

void PlaceEdit(App* app) {
  RECT rc;
  GetClientRect(app->window, &rc);
  const Layout l = LayoutFor(rc.right, rc.bottom);
  const int h = 32;
  SetWindowPos(app->edit, nullptr, static_cast<int>(l.textBox.x) - kEditWidth / 2, static_cast<int>(l.textBox.y) - h / 2,
               kEditWidth, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

void ReadClipboard(App* app) {
  for (int attempt = 0; attempt < 10; ++attempt) {
    if (OpenClipboard(app->window)) {
      std::string text;
      bool have = false;
      if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h))) {
          text = ToUtf8(p, static_cast<int>(std::wcslen(p)));
          have = true;
          GlobalUnlock(h);
        }
      }
      CloseClipboard();
      if (have) app->rec->Clipboard(NowUs(), text);
      return;
    }
    Sleep(10);  // another process holds it
  }
}

void PointerButton(App* app, HWND hwnd, int button, bool down, LPARAM lp) {
  const Point p{static_cast<double>(GET_X_LPARAM(lp)), static_cast<double>(GET_Y_LPARAM(lp))};
  if (down) {
    SetCapture(hwnd);
    app->pointer.Press(button, p);
    return;
  }
  const PointerResult r = app->pointer.Release(button, p);
  if (GetCapture() == hwnd) ReleaseCapture();
  if (r.kind == PointerResult::kClick) app->rec->Click(NowUs(), r.button, r.to);
  if (r.kind == PointerResult::kDrag) app->rec->DragEnd(NowUs(), r.button, r.from, r.to, r.steps);
  SetFocus(app->edit);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  App* app = g_app;
  if (!app) return DefWindowProcW(hwnd, msg, wp, lp);
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc;
      GetClientRect(hwnd, &rc);
      Paint(app, hdc, rc.right, rc.bottom);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_SIZE:
      if (app->edit) PlaceEdit(app);
      return 0;
    case WM_LBUTTONDOWN: PointerButton(app, hwnd, 1, true, lp); return 0;
    case WM_LBUTTONUP: PointerButton(app, hwnd, 1, false, lp); return 0;
    case WM_MBUTTONDOWN: PointerButton(app, hwnd, 2, true, lp); return 0;
    case WM_MBUTTONUP: PointerButton(app, hwnd, 2, false, lp); return 0;
    case WM_RBUTTONDOWN: PointerButton(app, hwnd, 3, true, lp); return 0;
    case WM_RBUTTONUP: PointerButton(app, hwnd, 3, false, lp); return 0;
    case WM_MOUSEMOVE:
      app->pointer.Motion(Point{static_cast<double>(GET_X_LPARAM(lp)), static_cast<double>(GET_Y_LPARAM(lp))});
      return 0;
    case WM_COMMAND:
      if (LOWORD(wp) == kEditId && HIWORD(wp) == EN_CHANGE) {
        const int n = GetWindowTextLengthW(app->edit);
        std::wstring w(static_cast<size_t>(n) + 1, L'\0');
        const int got = GetWindowTextW(app->edit, w.data(), n + 1);
        app->rec->Typed(NowUs(), ToUtf8(w.c_str(), got));
      }
      return 0;
    case WM_CLIPBOARDUPDATE:
      ReadClipboard(app);
      return 0;
    case WM_ACTIVATE:
      if (LOWORD(wp) == WA_INACTIVE && app->ready) app->rec->Lost();
      return 0;
    case WM_SETFOCUS:
      SetFocus(app->edit);
      return 0;
    case WM_DESTROY:
      RemoveClipboardFormatListener(hwnd);
      PostQuitMessage(0);
      return 0;
    default:
      return DefWindowProcW(hwnd, msg, wp, lp);
  }
}

// Messages that go to the Edit (keys) or to the window under the focus
// (wheel) are recorded here, before they are dispatched.
void Intercept(App* app, const MSG& m) {
  switch (m.message) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP:
      OnKey(app, m);
      break;
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
      int& acc = m.message == WM_MOUSEWHEEL ? app->wheelV : app->wheelH;
      acc += GET_WHEEL_DELTA_WPARAM(m.wParam);
      const int notches = acc / WHEEL_DELTA;
      acc -= notches * WHEEL_DELTA;
      if (notches != 0) {
        // Up and left are negative, as for the other targets.
        if (m.message == WM_MOUSEWHEEL) app->rec->Scroll(NowUs(), 0, -notches);
        else app->rec->Scroll(NowUs(), notches, 0);
      }
      break;
    }
    default:
      break;
  }
}

// "WxH" with both parts whole numbers.
bool ParseSize(const std::string& s, int* w, int* h) {
  char* end = nullptr;
  const long a = std::strtol(s.c_str(), &end, 10);
  if (end == s.c_str() || *end != 'x') return false;
  const char* rest = end + 1;
  const long b = std::strtol(rest, &end, 10);
  if (end == rest || *end != '\0') return false;
  *w = static_cast<int>(a);
  *h = static_cast<int>(b);
  return true;
}

std::string WideArg(const wchar_t* w) { return ToUtf8(w, static_cast<int>(std::wcslen(w))); }

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::string workDir;
  int winW = 0, winH = 0;
  App app;
  for (int i = 1; i < argc; ++i) {
    const std::string a = WideArg(argv[i]);
    if (a == "--help" || a == "-h") {
      std::fputs(kUsage, stdout);
      return 0;
    }
    if (a == "--work-dir" && i + 1 < argc) {
      workDir = WideArg(argv[++i]);
    } else if (a == "--windowed" && i + 1 < argc) {
      if (!ParseSize(WideArg(argv[++i]), &winW, &winH) || winW < 320 || winH < 240) {
        std::fputs(kUsage, stderr);
        return 2;
      }
      app.mode = "windowed";
    } else if (a == "--set-clipboard" && i + 1 < argc) {
      app.setClipboard = WideArg(argv[++i]);
    } else {
      std::fputs(kUsage, stderr);
      return 2;
    }
  }
  if (workDir.empty()) {
    std::fputs(kUsage, stderr);
    return 2;
  }
  shs::e2e::Recorder rec(workDir);
  if (!rec.ok()) {
    std::fprintf(stderr, "e2e_target: cannot write to %s\n", workDir.c_str());
    return 1;
  }
  app.rec = &rec;
  g_app = &app;
  // A scheduled task starts this with a console: close it, it would take the focus.
  FreeConsole();

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = WndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = L"ShinphonyScreenE2ETarget";
  if (!RegisterClassExW(&wc)) return 1;

  int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w = CW_USEDEFAULT, h = CW_USEDEFAULT;
  DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
  if (winW > 0) {
    RECT r{0, 0, winW, winH};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, GetDpiForSystem());
    w = r.right - r.left;
    h = r.bottom - r.top;
    x = 80;
    y = 80;
  } else {
    style = WS_POPUP | WS_CLIPCHILDREN;
    x = 0;
    y = 0;
    w = GetSystemMetrics(SM_CXSCREEN);
    h = GetSystemMetrics(SM_CYSCREEN);
  }
  app.window = CreateWindowExW(0, wc.lpszClassName, L"Screen host E2E target", style, x, y, w, h, nullptr, nullptr, inst,
                               nullptr);
  if (!app.window) return 1;
  app.counterFont = CreateFontW(-48, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
  app.editFont = CreateFontW(-22, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  app.edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 0, 0, kEditWidth, 32,
                             app.window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditId)), inst, nullptr);
  SendMessageW(app.edit, WM_SETFONT, reinterpret_cast<WPARAM>(app.editFont), TRUE);
  PlaceEdit(&app);
  AddClipboardFormatListener(app.window);
  timeBeginPeriod(1);
  ShowWindow(app.window, SW_SHOW);
  SetForegroundWindow(app.window);
  SetFocus(app.edit);

  LARGE_INTEGER freq, next;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&next);
  const LONGLONG period = freq.QuadPart / 60;
  for (;;) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) {
        timeEndPeriod(1);
        return 0;
      }
      Intercept(&app, msg);
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart >= next.QuadPart) {
      next.QuadPart += period;
      if (now.QuadPart > next.QuadPart + 4 * period) next.QuadPart = now.QuadPart + period;
      InvalidateRect(app.window, nullptr, FALSE);
      UpdateWindow(app.window);
      if (!app.ready && rec.frames() >= 2 && GetForegroundWindow() == app.window) {
        app.ready = true;
        WriteReady(&app);
      }
    }
    LARGE_INTEGER after;
    QueryPerformanceCounter(&after);
    const LONGLONG waitTicks = next.QuadPart - after.QuadPart;
    const DWORD waitMs = waitTicks > 0 ? static_cast<DWORD>(waitTicks * 1000 / freq.QuadPart) : 0;
    MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);
  }
}
