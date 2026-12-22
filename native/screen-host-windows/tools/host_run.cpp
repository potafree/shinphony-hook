// screen_host_run: the screen host on its own, for tests and manual checks.
//   screen_host_run [--state-dir DIR] [--seconds N] [--codec auto|hevc|h264]
//                   [--udp-bind IP] [--udp-ports MIN-MAX]
// --udp-bind offers UDP media on that address to every ticket, loopback
// included (tests; tickets from screen arm carry their own bindIp).
// Without --state-dir it reads the folder from "<exe>.state-dir" next to the
// executable (a test stand-in for the Hook App, started with no arguments).
// Must run in the signed-in desktop session.
#include <windows.h>

#include <cwchar>
#include <fstream>
#include <string>

#include "screen_host/host_win.h"
#include "screen_host/pipeline_win.h"

int wmain(int argc, wchar_t** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  std::wstring stateDir;
  int seconds = 0;
  std::wstring statsPath;  // per-stage pipeline counters, rewritten every second
  shs::ScreenHost::Options o;
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i];
    if (a == L"--state-dir" && i + 1 < argc) stateDir = argv[++i];
    else if (a == L"--seconds" && i + 1 < argc) seconds = _wtoi(argv[++i]);
    else if (a == L"--stats" && i + 1 < argc) statsPath = argv[++i];
    else if (a == L"--udp-bind" && i + 1 < argc) {
      const std::wstring ip = argv[++i];
      for (wchar_t c : ip) o.udpOverride.bindIp += c < 0x80 ? static_cast<char>(c) : '?';  // a literal is ASCII
      uint8_t raw[16];
      size_t n = 0;
      if (!shs::ParseIpLiteral(o.udpOverride.bindIp, raw, &n)) return 2;
    } else if (a == L"--udp-ports" && i + 1 < argc) {
      unsigned lo = 0, hi = 0;
      if (swscanf_s(argv[++i], L"%u-%u", &lo, &hi) != 2 || lo < 1 || hi > 65535 || lo > hi) return 2;
      o.udpOverride.portMin = static_cast<uint16_t>(lo);
      o.udpOverride.portMax = static_cast<uint16_t>(hi);
    } else if (a == L"--codec" && i + 1 < argc) {
      const std::wstring c = argv[++i];
      o.codec = c == L"hevc" ? shs::CodecPreference::kHevc
                : c == L"h264" ? shs::CodecPreference::kH264
                               : shs::CodecPreference::kAuto;
    }
  }
  if (stateDir.empty()) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wifstream f(std::wstring(exe) + L".state-dir");
    std::getline(f, stateDir);
    while (!stateDir.empty() && (stateDir.back() == L'\r' || stateDir.back() == L' ')) stateDir.pop_back();
  }
  if (stateDir.empty()) return 2;
  // One instance per state folder.
  std::wstring mutexName = L"Local\\ShinphonyScreenHost-";
  for (wchar_t c : stateDir) mutexName += (c == L'\\' || c == L':') ? L'_' : c;
  HANDLE single = CreateMutexW(nullptr, TRUE, mutexName.c_str());
  if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
  o.stateDir = stateDir;
  shs::ScreenHost host(o);
  if (!host.Start(true)) return 1;
  for (int elapsed = 0; seconds <= 0 || elapsed < seconds; ++elapsed) {
    Sleep(1000);
    if (statsPath.empty()) continue;
    const auto& c = shs::GlobalPipelineCounters();
    char line[512];
    snprintf(line, sizeof line,
             "{\"acquired\":%lld,\"pictures\":%lld,\"heldBack\":%lld,\"encoded\":%lld,\"encoderBusy\":%lld,"
             "\"outputs\":%lld,\"acquireWaitUs\":%lld,\"convertUs\":%lld,\"encodeWaitUs\":%lld,\"encodeUs\":%lld,"
             "\"inputCalls\":%lld}\n",
             (long long)c.acquired, (long long)c.pictures, (long long)c.heldBack, (long long)c.encoded,
             (long long)c.encoderBusy, (long long)c.outputs, (long long)c.acquireWaitMicros,
             (long long)c.convertMicros, (long long)c.encodeWaitMicros, (long long)c.encodeMicros,
             (long long)c.inputCalls);
    std::ofstream(statsPath, std::ios::binary | std::ios::trunc) << line;
  }
  host.Stop();
  if (single) CloseHandle(single);
  return 0;
}
