#include "mock_host.h"

#include <chrono>
#include <type_traits>
#include <variant>

#include "e2e_probe.h"

namespace shs_test {

namespace p = shs::proto;

bool MockHost::Start() {
  if (!listener_.Listen(0)) return false;
  thread_ = std::thread([this] { Serve(); });
  return true;
}

void MockHost::Join() {
  if (thread_.joinable()) thread_.join();
  listener_.Close();
}

void MockHost::Serve() {
  shs::net::Socket s = listener_.Accept(5000);
  if (!s.valid()) return;
  auto send = [&](const p::Bytes& b) { return s.SendAll(b.data(), b.size()); };
  p::Reader reader;
  reader.set_max_payload(p::kMaxPreAuthPayload);
  bool authed = false, paused = false, keyframe = true;
  const int64_t start = shs::probe::NowMicros();
  int64_t nextFrame = 0, nextTiming = 0;
  p::Bytes sample(4 + config_.frameBytes, 0x11);
  sample[0] = static_cast<uint8_t>(config_.frameBytes >> 24);
  sample[1] = static_cast<uint8_t>(config_.frameBytes >> 16);
  sample[2] = static_cast<uint8_t>(config_.frameBytes >> 8);
  sample[3] = static_cast<uint8_t>(config_.frameBytes);
  sample[4] = 0x26;  // an HEVC IDR slice header byte; the content does not matter
  uint8_t buf[4096];
  while (shs::probe::NowMicros() - start < 30'000'000) {
    const int n = s.Recv(buf, sizeof buf, 1);
    if (n == 0 || n == -2) break;
    if (n > 0) {
      std::vector<p::ClientMessage> msgs;
      if (reader.Feed(buf, static_cast<size_t>(n), &msgs) != p::ReadStatus::kOk) break;
      bool bye = false;
      for (const p::ClientMessage& m : msgs) {
        received.push_back(m);
        std::visit(
            [&](const auto& v) {
              using T = std::decay_t<decltype(v)>;
              if constexpr (std::is_same_v<T, p::Hello>) {
                if (v.token != config_.token) {
                  send(p::Bye(p::ByeReason::kAuth, "unknown token"));
                  bye = true;
                  return;
                }
                authed = true;
                reader.set_max_payload(p::kMaxPayload);
                send(p::Accepted());
                send(p::Welcome(config_.width, config_.height, shs::Codec::kHevc));
                send(p::VideoFormat(shs::Codec::kHevc, {{0x40, 0x01}, {0x42, 0x01}, {0x44, 0x01}}));
                send(p::Stats(p::StatsInfo{6'000'000, config_.width, config_.height, 0, 0, 0, 0}));
                send(p::Cursor(config_.cursorX, config_.cursorY, true));
              } else if constexpr (std::is_same_v<T, p::Ping>) {
                send(p::Pong(v.clockMicros));
              } else if constexpr (std::is_same_v<T, p::KeyframeRequest>) {
                keyframe = true;
              } else if constexpr (std::is_same_v<T, p::Pause>) {
                paused = true;
              } else if constexpr (std::is_same_v<T, p::Resume>) {
                paused = false;
                keyframe = true;
              } else if constexpr (std::is_same_v<T, p::RegionRequest>) {
                send(v.width == 0 ? p::Region(0, 0, 0, 0) : p::Region(v.x, v.y, v.width, v.height));
                keyframe = true;
              } else if constexpr (std::is_same_v<T, p::Pointer>) {
                send(p::Cursor(v.x, v.y, true));
              } else if constexpr (std::is_same_v<T, p::Clipboard>) {
                send(p::HostClipboard("host text"));
              }
            },
            m);
        if (bye) break;
      }
      if (bye) {
        // Like a host: FIN after Bye, then read until the peer closes. Closing
        // with unread data would reset the connection, and Windows then drops
        // the Bye before the probe reads it.
        s.ShutdownSend();
        const int64_t until = shs::probe::NowMicros() + 2'000'000;
        while (shs::probe::NowMicros() < until) {
          const int r = s.Recv(buf, sizeof buf, 50);
          if (r == 0 || r == -2) break;
        }
        break;
      }
    }
    const int64_t now = shs::probe::NowMicros();
    if (!authed) continue;
    if (now >= nextFrame) {
      nextFrame = now + int64_t{config_.frameIntervalMs} * 1000;
      if (!paused) {
        const uint64_t stamp = static_cast<uint64_t>(now - config_.captureLagMicros + config_.clockSkewMicros);
        if (!send(p::VideoFrame(stamp, keyframe, sample.data(), sample.size()))) break;
        keyframe = false;
        ++framesSent;
      }
    }
    if (now >= nextTiming) {
      nextTiming = now + 500'000;
      send(p::Timing(p::TimingInfo{3000, 200, 1, true, static_cast<uint32_t>(framesSent), static_cast<uint32_t>(framesSent)}));
    }
  }
}

}  // namespace shs_test
