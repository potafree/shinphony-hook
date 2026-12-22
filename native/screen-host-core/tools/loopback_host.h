// A screen host made of the real shs::Session, a synthetic video pipeline and
// the real UDP media socket, on any platform, for end-to-end checks of the
// UDP fast path with screen_e2e_probe --udp (the platform hosts need a
// desktop and a GPU; this needs neither). One session on a loopback TCP
// port, one thread, synthetic HEVC-shaped access units (a keyframe with
// parameter sets on request).
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "probe_net.h"
#include "screen_host/session.h"
#include "screen_host/ticket.h"

namespace shs::loopback {

struct Config {
  std::string token = "loopback-token";
  int width = 640, height = 360;
  int fps = 60;
  size_t frameBytes = 3000;      // a P-frame's sample
  size_t keyframeBytes = 30000;  // a keyframe's
  UdpBinding udp;                // bindIp empty: no UDP (no UdpOffer)
  int seconds = 30;              // the session ends after this long
};

struct Report {
  bool served = false;  // a client authenticated
  Session::UdpCounters udp;
  int framesEncoded = 0, keyframes = 0;
  // Datagrams the UDP socket sent, by inner type, before and after the
  // first activation: the anti-amplification check.
  uint64_t probeAcksSent = 0, videoDatagramsBeforeActivate = 0;
};

class Host {
 public:
  explicit Host(Config config) : config_(std::move(config)) {}
  ~Host() { Join(); }
  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;

  // Listens on a free loopback port and serves one session on a thread.
  bool Start();
  int port() const { return listener_.port(); }
  void Join();
  void Stop() { stop_ = true; }
  // After Join.
  const Report& report() const { return report_; }

 private:
  void Serve();

  Config config_;
  net::Listener listener_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  Report report_;
};

}  // namespace shs::loopback
