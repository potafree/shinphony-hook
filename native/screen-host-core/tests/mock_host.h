// A loopback engine C host for the probe's tests: one session, synthetic
// frames stamped with the steady clock, and answers to what the probe sends.
// It decodes the probe's messages with the host's own Reader.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "probe_net.h"
#include "screen_host/protocol.h"

namespace shs_test {

struct MockHostConfig {
  std::string token = "mock-token";
  uint16_t width = 640, height = 360;
  int frameIntervalMs = 10;
  int64_t captureLagMicros = 5000;  // frames are stamped this much before they are sent
  int64_t clockSkewMicros = 0;      // added to the stamps (a host on another clock)
  uint16_t cursorX = 100, cursorY = 80;
  size_t frameBytes = 1000;
};

class MockHost {
 public:
  explicit MockHost(MockHostConfig config) : config_(std::move(config)) {}
  ~MockHost() { Join(); }
  MockHost(const MockHost&) = delete;
  MockHost& operator=(const MockHost&) = delete;

  // Listens on a free loopback port and serves one session on a thread.
  bool Start();
  int port() const { return listener_.port(); }
  // Waits for the session to end (the probe closed, or 30 s).
  void Join();

  // What the probe sent, in order (read after Join).
  std::vector<shs::proto::ClientMessage> received;
  int framesSent = 0;

 private:
  void Serve();

  MockHostConfig config_;
  shs::net::Listener listener_;
  std::thread thread_;
};

}  // namespace shs_test
