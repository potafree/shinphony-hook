// screen_udp_loopback_host: one engine C session made of the real
// shs::Session and UDP media socket with synthetic video, for checking
// screen_e2e_probe --udp on any machine (tools/loopback_host.h).
//
//   screen_udp_loopback_host --token-file FILE [--udp-bind IP] [--udp-ports MIN-MAX]
//                            [--seconds N] [--fps N] [--port-file FILE]
//
// It listens on a free 127.0.0.1 port (printed, and written to --port-file),
// serves one client, and prints one JSON line about the UDP path when the
// session ends. Without --udp-bind there is no UDP (no UdpOffer), as for a
// ticket without bindIp.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include "loopback_host.h"

namespace {

void Usage(FILE* f) {
  std::fprintf(f,
               "usage: screen_udp_loopback_host --token-file FILE [--udp-bind IP] [--udp-ports MIN-MAX]\n"
               "                                [--seconds N] [--fps N] [--port-file FILE]\n");
}

}  // namespace

int main(int argc, char** argv) {
  shs::loopback::Config c;
  std::string tokenFile, portFile;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
    if (a == "--help" || a == "-h") {
      Usage(stdout);
      return 0;
    } else if (a == "--token-file") {
      tokenFile = next();
    } else if (a == "--udp-bind") {
      c.udp.bindIp = next();
      uint8_t ip[16];
      size_t n = 0;
      if (!shs::ParseIpLiteral(c.udp.bindIp, ip, &n)) {
        Usage(stderr);
        return 2;
      }
    } else if (a == "--udp-ports") {
      const std::string v = next();
      char* end = nullptr;
      const unsigned long lo = std::strtoul(v.c_str(), &end, 10);
      const unsigned long hi = *end == '-' ? std::strtoul(end + 1, &end, 10) : 0;
      if (v.empty() || *end != '\0' || lo < 1 || hi > 65535 || lo > hi) {
        Usage(stderr);
        return 2;
      }
      c.udp.portMin = static_cast<uint16_t>(lo);
      c.udp.portMax = static_cast<uint16_t>(hi);
    } else if (a == "--seconds") {
      c.seconds = std::atoi(next().c_str());
    } else if (a == "--fps") {
      c.fps = std::atoi(next().c_str());
    } else if (a == "--port-file") {
      portFile = next();
    } else {
      Usage(stderr);
      return 2;
    }
  }
  if (tokenFile.empty() || c.seconds <= 0 || c.fps <= 0) {
    Usage(stderr);
    return 2;
  }
  {
    std::ifstream f(tokenFile, std::ios::binary);
    if (!f || !std::getline(f, c.token) || c.token.empty()) {
      std::fprintf(stderr, "screen_udp_loopback_host: cannot read the token\n");
      return 2;
    }
    while (!c.token.empty() && (c.token.back() == '\r' || c.token.back() == ' ')) c.token.pop_back();
  }
  shs::loopback::Host host(c);
  if (!host.Start()) {
    std::fprintf(stderr, "screen_udp_loopback_host: cannot listen\n");
    return 1;
  }
  std::printf("listening %d\n", host.port());
  std::fflush(stdout);
  if (!portFile.empty()) std::ofstream(portFile) << host.port() << "\n";
  host.Join();
  const auto& r = host.report();
  std::printf(
      "{\"served\":%s,\"offers\":%llu,\"activations\":%llu,\"fallbacks\":%llu,\"refusedActivations\":%llu,"
      "\"framesUdp\":%llu,\"framesTcp\":%llu,\"recoveryKeyframes\":%llu,\"probeAcksSent\":%llu,"
      "\"videoDatagramsBeforeActivate\":%llu,\"videoDatagramsOut\":%llu,\"heartbeats\":%llu,"
      "\"encoderTargetBps\":%lld}\n",
      r.served ? "true" : "false", static_cast<unsigned long long>(r.udp.offers),
      static_cast<unsigned long long>(r.udp.activations), static_cast<unsigned long long>(r.udp.fallbacks),
      static_cast<unsigned long long>(r.udp.refusedActivations), static_cast<unsigned long long>(r.udp.framesUdp),
      static_cast<unsigned long long>(r.udp.framesTcp), static_cast<unsigned long long>(r.udp.recoveryKeyframes),
      static_cast<unsigned long long>(r.probeAcksSent),
      static_cast<unsigned long long>(r.videoDatagramsBeforeActivate),
      static_cast<unsigned long long>(r.udp.videoDatagramsOut), static_cast<unsigned long long>(r.udp.heartbeats),
      static_cast<long long>(r.udp.encoderTargetBps));
  return r.served ? 0 : 1;
}
