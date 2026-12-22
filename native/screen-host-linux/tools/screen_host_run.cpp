// screen_host_run: the Linux screen host on its own, for tests and manual
// checks (the Hook App embeds the same ScreenHost).
//
//   screen_host_run [--state-dir DIR] [--seconds N] [--codec auto|hevc|h264]
//                   [--encoder auto|vaapi|openh264] [--synthetic WxH] [--fps N]
//                   [--stats FILE] [--udp-bind IP] [--udp-ports MIN-MAX]
//   screen_host_run --grant [--state-dir DIR] [--parent-window ID]
//
// --grant asks for the portal's screen and input grant (a dialog on this
// desktop; run it in the user's graphical session) and exits. Otherwise the
// host runs until SIGINT/SIGTERM or N seconds, one per state folder.
// --synthetic serves a test pattern instead of the screen (no portal).
// --udp-bind offers UDP media on that address to every ticket, loopback
// included (tests; tickets from screen arm carry their own bindIp).
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "screen_host/host_linux.h"
#include "screen_host/pipeline_linux.h"
#include "screen_host/portal_linux.h"
#include "screen_host/posix_fs.h"

namespace {

std::atomic<bool> g_stop{false};

void Usage(FILE* f) {
  std::fprintf(f,
               "usage: screen_host_run [--state-dir DIR] [--seconds N] [--codec auto|hevc|h264]\n"
               "                       [--encoder auto|vaapi|openh264] [--synthetic WxH] [--fps N] [--stats FILE]\n"
               "                       [--udp-bind IP] [--udp-ports MIN-MAX]\n"
               "       screen_host_run --grant [--state-dir DIR] [--parent-window ID]\n");
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args(argv, argv + argc);
  int seconds = 0, fps = 60, synthW = 0, synthH = 0;
  bool grant = false;
  std::string statsPath, parent;
  shs::ScreenHost::Options o;
  for (size_t i = 1; i < args.size(); ++i) {
    const std::string& a = args[i];
    auto next = [&]() -> std::string { return i + 1 < args.size() ? args[++i] : std::string(); };
    if (a == "--help" || a == "-h") {
      Usage(stdout);
      return 0;
    } else if (a == "--state-dir") {
      next();  // ResolveStateDir reads it
    } else if (a == "--seconds") {
      seconds = std::atoi(next().c_str());
    } else if (a == "--fps") {
      fps = std::atoi(next().c_str());
    } else if (a == "--stats") {
      statsPath = next();
    } else if (a == "--grant") {
      grant = true;
    } else if (a == "--parent-window") {
      parent = next();
    } else if (a == "--synthetic") {
      if (std::sscanf(next().c_str(), "%dx%d", &synthW, &synthH) != 2 || synthW < 16 || synthH < 16) {
        Usage(stderr);
        return 2;
      }
    } else if (a == "--udp-bind") {
      o.udpOverride.bindIp = next();
      uint8_t ip[16];
      size_t n = 0;
      if (!shs::ParseIpLiteral(o.udpOverride.bindIp, ip, &n)) {
        Usage(stderr);
        return 2;
      }
    } else if (a == "--udp-ports") {
      unsigned lo = 0, hi = 0;
      if (std::sscanf(next().c_str(), "%u-%u", &lo, &hi) != 2 || lo < 1 || hi > 65535 || lo > hi) {
        Usage(stderr);
        return 2;
      }
      o.udpOverride.portMin = static_cast<uint16_t>(lo);
      o.udpOverride.portMax = static_cast<uint16_t>(hi);
    } else if (a == "--codec") {
      const std::string c = next();
      o.codec = c == "hevc" ? shs::CodecPreference::kHevc
                : c == "h264" ? shs::CodecPreference::kH264
                              : shs::CodecPreference::kAuto;
    } else if (a == "--encoder") {
      const std::string e = next();
      o.encoder = e == "vaapi" ? shs::EncoderKind::kVaapi
                  : e == "openh264" ? shs::EncoderKind::kOpenH264
                                    : shs::EncoderKind::kAuto;
    } else {
      Usage(stderr);
      return 2;
    }
  }
  const char* env = std::getenv("SHINPHONY_HOOK_STATE_DIR");
  const char* home = std::getenv("HOME");
  o.stateDir = shs::ResolveStateDir(args, env ? env : "", home ? home : "");
  if (o.stateDir.empty()) {
    std::fprintf(stderr, "screen_host_run: no state folder (--state-dir or HOME)\n");
    return 2;
  }
  if (grant) {
    shs::PortalOptions po;
    po.stateDir = o.stateDir;
    po.parentWindow = parent;
    std::string error;
    const shs::PortalResult r = shs::RequestPortalGrant(po, &error);
    std::printf("{\"grant\":\"%s\"%s%s%s}\n", shs::PortalResultName(r), error.empty() ? "" : ",\"error\":\"",
                error.c_str(), error.empty() ? "" : "\"");
    return r == shs::PortalResult::kOk ? 0 : 1;
  }
  o.syntheticWidth = synthW;
  o.syntheticHeight = synthH;
  o.syntheticFps = fps;

  // One instance per state folder.
  mkdir(o.stateDir.c_str(), 0700);
  const std::string hostDir = o.stateDir + "/screen-host";
  if (!shs::posixfs::MakePrivateDir(hostDir)) {
    std::fprintf(stderr, "screen_host_run: %s is not a private folder\n", hostDir.c_str());
    return 1;
  }
  const int lock = open((hostDir + "/host.lock").c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) return 0;

  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa{};
  sa.sa_handler = [](int) { g_stop = true; };
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);

  shs::ScreenHost host(o);
  if (!host.Start(true)) {
    std::fprintf(stderr, "screen_host_run: cannot start (state folders not private?)\n");
    return 1;
  }
  std::printf("%s\n", host.StatusJson().c_str());
  std::fflush(stdout);
  for (int ms = 0; !g_stop && (seconds <= 0 || ms < seconds * 1000); ms += 100) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (statsPath.empty() || ms % 1000 != 0) continue;
    const auto& c = shs::GlobalPipelineCounters();
    char line[512];
    std::snprintf(line, sizeof line,
                  "{\"updates\":%lld,\"pictures\":%lld,\"heldBack\":%lld,\"encoded\":%lld,\"encodeFailed\":%lld,"
                  "\"encodeUs\":%lld,\"captureToEncodedUs\":%lld}\n",
                  (long long)c.updates, (long long)c.pictures, (long long)c.heldBack, (long long)c.encoded,
                  (long long)c.encodeFailed, (long long)c.encodeMicros, (long long)c.captureToEncodedMicros);
    std::ofstream(statsPath, std::ios::binary | std::ios::trunc) << line;
  }
  host.Stop();
  close(lock);
  return 0;
}
