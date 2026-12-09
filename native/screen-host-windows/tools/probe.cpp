// screen_host_probe: an engine C client for end-to-end checks of a running
// host. It hands over a token like `shinphony-hook screen arm` (an owner-only
// ticket, then waits for the ack), connects to the port in status.json, reads
// for N seconds (pinging once a second), and prints one JSON line. It sends
// no input. --dump writes the video as an Annex B stream.
//
//   screen_host_probe --state-dir DIR [--seconds N] [--max WxH] [--dump FILE]
//                     [--keyframe-at S] [--pause-at S] [--preset N]
//                     [--region-at S x,y,w,h]... (w 0: the whole picture again)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "screen_host/protocol.h"
#include "screen_host/win_acl.h"

namespace {

using Bytes = std::vector<uint8_t>;
namespace p = shs::proto;

std::string Hex(size_t bytes) {
  std::vector<uint8_t> r(bytes);
  BCryptGenRandom(nullptr, r.data(), static_cast<ULONG>(r.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  static const char* d = "0123456789abcdef";
  std::string s;
  for (uint8_t b : r) {
    s += d[b >> 4];
    s += d[b & 15];
  }
  return s;
}

std::string ReadFile(const std::wstring& path) {
  std::ifstream f(path, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

int JsonInt(const std::string& json, const std::string& key) {
  const auto at = json.find("\"" + key + "\":");
  return at == std::string::npos ? 0 : std::atoi(json.c_str() + at + key.size() + 3);
}

uint64_t U64(const Bytes& b, size_t at) {
  uint64_t v = 0;
  for (size_t i = 0; i < 8; ++i) v = (v << 8) | b[at + i];
  return v;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::wstring stateDir, dumpPath;
  int pingEveryMs = 1000;
  int maxFps = 0;
  std::wstring logPath;  // a timeline, flushed as it goes
  int inputEvery = 0;    // > 0: a pointer move (no buttons) every N seconds
  // Moves the pointer to the picture's centre and back to where it was (no
  // buttons), checked through the host's Cursor messages.
  bool inputCheck = false;  // > 0: Settings with this max fps right after Hello
  std::string givenToken;  // armed already (e.g. by `shinphony-hook screen arm`)
  int seconds = 5, maxW = 0, maxH = 0, keyframeAt = -1, pauseAt = -1, preset = 0;
  // RegionRequests to send: when (ms), what; and per request when Region
  // came back and the keyframes after it (ms after the request).
  struct RegionStep {
    double atMs = 0;
    int x = 0, y = 0, w = 0, h = 0;
    bool sent = false;
    double askedMs = -1, toldMs = -1;
    int told[4] = {-1, -1, -1, -1};
    std::vector<double> keyframesMs;
  };
  std::vector<RegionStep> regionSteps;
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i];
    if (a == L"--state-dir" && i + 1 < argc) stateDir = argv[++i];
    else if (a == L"--seconds" && i + 1 < argc) seconds = _wtoi(argv[++i]);
    else if (a == L"--dump" && i + 1 < argc) dumpPath = argv[++i];
    else if (a == L"--keyframe-at" && i + 1 < argc) keyframeAt = _wtoi(argv[++i]);
    else if (a == L"--pause-at" && i + 1 < argc) pauseAt = _wtoi(argv[++i]);
    else if (a == L"--fps" && i + 1 < argc) maxFps = _wtoi(argv[++i]);
    else if (a == L"--preset" && i + 1 < argc) preset = _wtoi(argv[++i]);
    else if (a == L"--region-at" && i + 2 < argc) {
      RegionStep r;
      r.atMs = _wtof(argv[++i]) * 1000;
      swscanf_s(argv[++i], L"%d,%d,%d,%d", &r.x, &r.y, &r.w, &r.h);
      regionSteps.push_back(r);
    }
    else if (a == L"--log" && i + 1 < argc) logPath = argv[++i];
    else if (a == L"--input-every" && i + 1 < argc) inputEvery = _wtoi(argv[++i]);
    else if (a == L"--input-check") inputCheck = true;
    else if (a == L"--token" && i + 1 < argc) {
      const std::wstring t = argv[++i];
      for (wchar_t c : t) givenToken.push_back(static_cast<char>(c & 0x7F));
    } else if (a == L"--ping-ms" && i + 1 < argc) pingEveryMs = std::max(10, _wtoi(argv[++i]));
    else if (a == L"--max" && i + 1 < argc) swscanf_s(argv[++i], L"%dx%d", &maxW, &maxH);
  }
  if (stateDir.empty()) return 2;
  const std::wstring tickets = stateDir + L"\\screen-host\\tickets";
  const std::string token = givenToken.empty() ? Hex(32) : givenToken, nonce = Hex(8);
  const std::wstring wnonce(nonce.begin(), nonce.end());
  const std::wstring tmp = tickets + L"\\." + wnonce + L".tmp";
  const std::string body = "{\"v\":1,\"token\":\"" + token + "\",\"nonce\":\"" + nonce + "\"}";
  double armMs = 0;
  if (givenToken.empty()) {
  if (!shs::WritePrivateFile(tmp, body) ||
      !MoveFileExW(tmp.c_str(), (tickets + L"\\" + wnonce + L".json").c_str(), 0)) {
    std::printf("{\"ok\":false,\"step\":\"ticket\"}\n");
    return 1;
  }
  const auto armStart = std::chrono::steady_clock::now();
  std::string ack;
  for (int i = 0; i < 100 && ack.empty(); ++i) {
    ack = ReadFile(tickets + L"\\" + wnonce + L".ack");
    if (ack.empty()) Sleep(50);
  }
  armMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - armStart).count();
  DeleteFileW((tickets + L"\\" + wnonce + L".ack").c_str());
  if (ack.find("\"ok\":true") == std::string::npos) {
    std::printf("{\"ok\":false,\"step\":\"ack\",\"ack\":%s}\n", ack.empty() ? "null" : ack.c_str());
    return 1;
  }
  }
  const int port = JsonInt(ReadFile(stateDir + L"\\screen-host\\status.json"), "port");

  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<u_short>(port));
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (port == 0 || connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    std::printf("{\"ok\":false,\"step\":\"connect\",\"port\":%d}\n", port);
    return 1;
  }
  BOOL nodelay = TRUE;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof nodelay);
  auto sendMsg = [&](const Bytes& b) { send(s, reinterpret_cast<const char*>(b.data()), static_cast<int>(b.size()), 0); };
  const auto t0 = std::chrono::steady_clock::now();
  sendMsg(p::EncodeClient(p::Hello{1, token, static_cast<uint16_t>(maxW), static_cast<uint16_t>(maxH)}));
  if (maxFps > 0 || preset > 0) {
    sendMsg(p::EncodeClient(p::Settings{static_cast<uint8_t>(preset), 0, static_cast<uint8_t>(maxFps), static_cast<uint16_t>(maxW),
                                        static_cast<uint16_t>(maxH)}));
  }
  DWORD timeout = 200;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);

  std::map<int, int> counts;
  Bytes buf;
  std::ofstream dump;
  if (!dumpPath.empty()) dump.open(dumpPath, std::ios::binary);
  int width = 0, height = 0, codec = 0, keyframes = 0, frames = 0, byeReason = 0, lastDesktop = -1;
  uint64_t videoBytes = 0;
  double acceptedMs = -1, firstFrameMs = -1;
  std::vector<double> pongMs;
  std::string lastTiming = "null";
  int cursorX = -1, cursorY = -1;
  int inputBlocked = -1;  // the last InputBlocked (0x8C), -1 none
  int inputState = 0;  // 0 waiting for a first Cursor, 1 moved to centre, 2 moved back, 3 done
  int origX = -1, origY = -1;
  double inputMoveMs = -1, inputBackMs = -1, inputSentAt = 0;
  uint32_t lastTargetBps = 0;
  int lastPingSecond = -1;
  bool keyframeSent = false, paused = false, resumed = false;
  const auto end = t0 + std::chrono::seconds(seconds);
  std::ofstream log;
  if (!logPath.empty()) log.open(logPath, std::ios::binary);
  int framesThisSecond = 0, keysThisSecond = 0, logSecond = 0, lastInputSecond = -1;
  auto logLine = [&](const std::string& line) {
    if (!log.is_open()) return;
    log << line << "\n";
    log.flush();
  };
  while (std::chrono::steady_clock::now() < end && byeReason == 0) {
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const int sec = static_cast<int>(ms / 1000);
    const int pingSlot = static_cast<int>(ms / pingEveryMs);
    if (pingSlot != lastPingSecond && !paused) {
      lastPingSecond = pingSlot;
      const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count();
      sendMsg(p::EncodeClient(p::Ping{static_cast<uint64_t>(now)}));
    }
    if (sec != logSecond) {
      char b[96];
      std::snprintf(b, sizeof b, "t=%d frames=%d keyframes=%d", logSecond, framesThisSecond, keysThisSecond);
      logLine(b);
      logSecond = sec;
      framesThisSecond = keysThisSecond = 0;
    }
    if (inputEvery > 0 && sec % inputEvery == 0 && sec != lastInputSecond && sec > 0) {
      lastInputSecond = sec;
      sendMsg(p::EncodeClient(p::Pointer{static_cast<uint16_t>(width / 2), static_cast<uint16_t>(height / 2), 0}));
      logLine("t=" + std::to_string(sec) + " sent pointer move");
    }
    if (inputCheck && inputState == 0 && cursorX >= 0 && width > 0 && sec >= 1) {
      origX = cursorX;
      origY = cursorY;
      inputState = 1;
      inputSentAt = ms;
      sendMsg(p::EncodeClient(p::Pointer{static_cast<uint16_t>(width / 2), static_cast<uint16_t>(height / 2), 0}));
    }
    if (keyframeAt >= 0 && sec >= keyframeAt && !keyframeSent) {
      keyframeSent = true;
      sendMsg(p::EncodeClient(p::KeyframeRequest{}));
    }
    for (RegionStep& r : regionSteps) {
      if (!r.sent && ms >= r.atMs) {
        r.sent = true;
        r.askedMs = ms;
        sendMsg(p::EncodeClient(p::RegionRequest{static_cast<uint16_t>(r.x), static_cast<uint16_t>(r.y),
                                                 static_cast<uint16_t>(r.w), static_cast<uint16_t>(r.h)}));
      }
    }
    if (pauseAt >= 0 && sec >= pauseAt && !paused) {
      paused = true;
      sendMsg(p::EncodeClient(p::Pause{}));
    }
    if (pauseAt >= 0 && paused && !resumed && sec >= pauseAt + 2) {
      resumed = true;
      paused = false;
      sendMsg(p::EncodeClient(p::Resume{}));
    }
    char tmpBuf[65536];
    const int n = recv(s, tmpBuf, sizeof tmpBuf, 0);
    if (n == 0) break;
    if (n < 0) {
      if (WSAGetLastError() == WSAETIMEDOUT) continue;
      break;
    }
    buf.insert(buf.end(), tmpBuf, tmpBuf + n);
    while (buf.size() >= 5) {
      const size_t len = (size_t{buf[1]} << 24) | (size_t{buf[2]} << 16) | (size_t{buf[3]} << 8) | buf[4];
      if (buf.size() < 5 + len) break;
      const uint8_t type = buf[0];
      Bytes pl(buf.begin() + 5, buf.begin() + 5 + static_cast<std::ptrdiff_t>(len));
      buf.erase(buf.begin(), buf.begin() + 5 + static_cast<std::ptrdiff_t>(len));
      ++counts[type];
      const double at = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      if (type == 0x86 && acceptedMs < 0) acceptedMs = at;
      RegionStep* step = nullptr;  // the last RegionRequest sent
      for (RegionStep& r : regionSteps) {
        if (r.sent) step = &r;
      }
      if (type == 0x8B && pl.size() == 8 && step) {
        step->toldMs = at - step->askedMs;
        for (int k = 0; k < 4; ++k) step->told[k] = (pl[2 * k] << 8) | pl[2 * k + 1];
      }
      if (type == 0x83 && pl.size() >= 9 && (pl[8] & 1) && step) step->keyframesMs.push_back(at - step->askedMs);
      if (type == 0x80 && pl.size() >= 7) {
        width = (pl[2] << 8) | pl[3];
        height = (pl[4] << 8) | pl[5];
        codec = pl[6];
      }
      if (type == 0x81 && pl.size() == 8) {
        const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now().time_since_epoch()).count();
        pongMs.push_back((static_cast<double>(now) - static_cast<double>(U64(pl, 0))) / 1000.0);
      }
      if (type == 0x8C && pl.size() == 1) {
        inputBlocked = pl[0];
        logLine("t=" + std::to_string(at / 1000.0) + " InputBlocked " + std::to_string(pl[0]));
      }
      if (type == 0x8E && !pl.empty()) {
        lastDesktop = pl[0];
        logLine("t=" + std::to_string(at / 1000.0) + " DesktopState " + std::to_string(pl[0]));
      }
      if (type == 0x80) logLine("t=" + std::to_string(at / 1000.0) + " Welcome");
      if (type == 0x8F) logLine("t=" + std::to_string(at / 1000.0) + " Bye " + std::to_string(pl.empty() ? 0 : pl[0]));
      if (type == 0x87 && pl.size() == 5) {
        cursorX = (pl[0] << 8) | pl[1];
        cursorY = (pl[2] << 8) | pl[3];
        const int cx = width / 2, cy = height / 2;
        if (inputState == 1 && std::abs(cursorX - cx) <= 2 && std::abs(cursorY - cy) <= 2) {
          inputMoveMs = at - inputSentAt;
          inputState = 2;
          inputSentAt = at;
          sendMsg(p::EncodeClient(p::Pointer{static_cast<uint16_t>(origX), static_cast<uint16_t>(origY), 0}));
        } else if (inputState == 2 && std::abs(cursorX - origX) <= 2 && std::abs(cursorY - origY) <= 2) {
          inputBackMs = at - inputSentAt;
          inputState = 3;
        }
      }
      if (type == 0x85 && pl.size() >= 4) {
        lastTargetBps = (uint32_t{pl[0]} << 24) | (uint32_t{pl[1]} << 16) | (uint32_t{pl[2]} << 8) | pl[3];
      }
      if (type == 0x8A && pl.size() == 19) {
        auto u32 = [&](size_t i) { return (uint32_t{pl[i]} << 24) | (uint32_t{pl[i + 1]} << 16) | (uint32_t{pl[i + 2]} << 8) | pl[i + 3]; };
        char t[200];
        std::snprintf(t, sizeof t, "{\"encodeUs\":%u,\"sendUs\":%u,\"lowLatency\":%d,\"framesSent\":%u,\"pictures\":%u}",
                      u32(0), u32(4), pl[10], u32(11), u32(15));
        lastTiming = t;
      }
      if (type == 0x8F && !pl.empty()) byeReason = pl[0];
      if (type == 0x82 && dump.is_open() && pl.size() >= 2) {
        size_t at2 = 2;
        for (int k = 0; k < pl[1] && at2 + 2 <= pl.size(); ++k) {
          const size_t l = (size_t{pl[at2]} << 8) | pl[at2 + 1];
          dump.write("\0\0\0\1", 4);
          dump.write(reinterpret_cast<const char*>(&pl[at2 + 2]), static_cast<std::streamsize>(l));
          at2 += 2 + l;
        }
      }
      if (type == 0x83 && pl.size() >= 9) {
        if (firstFrameMs < 0) firstFrameMs = at;
        ++frames;
        ++framesThisSecond;
        keysThisSecond += pl[8] & 1;
        keyframes += pl[8] & 1;
        videoBytes += pl.size() - 9;
        size_t at2 = 9;
        while (dump.is_open() && at2 + 4 <= pl.size()) {
          const size_t l = (size_t{pl[at2]} << 24) | (size_t{pl[at2 + 1]} << 16) | (size_t{pl[at2 + 2]} << 8) | pl[at2 + 3];
          dump.write("\0\0\0\1", 4);
          dump.write(reinterpret_cast<const char*>(&pl[at2 + 4]), static_cast<std::streamsize>(l));
          at2 += 4 + l;
        }
      }
    }
  }
  closesocket(s);
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::string types;
  for (auto& [t, c] : counts) {
    char b[32];
    std::snprintf(b, sizeof b, "%s\"0x%02X\":%d", types.empty() ? "" : ",", t, c);
    types += b;
  }
  std::string pongList;
  for (double v : pongMs) {
    char b[16];
    std::snprintf(b, sizeof b, "%s%.1f", pongList.empty() ? "" : ",", v);
    pongList += b;
  }
  std::string regions;
  for (const RegionStep& r : regionSteps) {
    char b[160];
    std::snprintf(b, sizeof b, "%s{\"asked\":[%d,%d,%d,%d],\"region\":[%d,%d,%d,%d],\"regionMs\":%.1f,\"keyframesMs\":[",
                  regions.empty() ? "" : ",", r.x, r.y, r.w, r.h, r.told[0], r.told[1], r.told[2], r.told[3], r.toldMs);
    regions += b;
    for (size_t k = 0; k < r.keyframesMs.size(); ++k) {
      std::snprintf(b, sizeof b, "%s%.1f", k ? "," : "", r.keyframesMs[k]);
      regions += b;
    }
    regions += "]}";
  }
  double pongAvg = 0;
  for (double v : pongMs) pongAvg += v;
  if (!pongMs.empty()) pongAvg /= pongMs.size();
  std::printf("{\"ok\":true,\"armMs\":%.1f,\"port\":%d,\"acceptedMs\":%.1f,\"firstFrameMs\":%.1f,\"width\":%d,"
              "\"height\":%d,\"codec\":%d,\"frames\":%d,\"keyframes\":%d,\"fps\":%.1f,\"mbps\":%.2f,\"pongMs\":%.2f,"
              "\"desktopState\":%d,\"bye\":%d,\"targetMbps\":%.2f,\"inputBlocked\":%d,\"input\":{\"done\":%s,\"toCentreMs\":%.1f,\"backMs\":%.1f,\"state\":%d,\"cursor\":[%d,%d],\"from\":[%d,%d]},\"pongs\":[%s],\"timing\":%s,\"regions\":[%s],\"types\":{%s}}\n",
              armMs, port, acceptedMs, firstFrameMs, width, height, codec, frames, keyframes, frames / secs,
              videoBytes * 8 / secs / 1e6, pongAvg, lastDesktop, byeReason, lastTargetBps / 1e6, inputBlocked, inputState == 3 ? "true" : "false", inputMoveMs, inputBackMs, inputState, cursorX, cursorY, origX, origY, pongList.c_str(), lastTiming.c_str(), regions.c_str(), types.c_str());
  return 0;
}
