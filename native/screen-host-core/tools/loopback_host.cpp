#include "loopback_host.h"

#include <algorithm>
#include <deque>
#include <mutex>

#include "e2e_probe.h"
#include "screen_host/udp_socket.h"
#include "screen_host/udp_wire.h"

namespace shs::loopback {

namespace {

namespace p = shs::proto;

// Capture + encode, synthetic: HEVC-shaped access units, a keyframe (with
// parameter sets) first and on request.
class SyntheticVideo : public VideoPipeline {
 public:
  explicit SyntheticVideo(const Config& c) : c_(c) {}
  VideoStart Start(int, int, int64_t bps, int) override {
    started = true;
    wantKey = true;
    bitsPerSecond = bps;
    VideoStart s;
    s.ok = true;
    s.width = c_.width;
    s.height = c_.height;
    s.codec = Codec::kHevc;
    s.lowLatency = true;
    return s;
  }
  void Stop() override { started = false; }
  void RequestKeyframe() override { wantKey = true; }
  void SetRate(int64_t bps, int) override { bitsPerSecond = bps; }
  void Refine() override { wantKey = refine = true; }
  bool SetRegion(const RegionPlan*, uint32_t e) override {
    epoch = e;
    wantKey = true;
    return true;
  }

  EncodedUnit Next(int64_t now) {
    EncodedUnit u;
    u.captureMicros = now - 2'000;
    u.encodedMicros = now;
    u.keyframe = wantKey;
    u.refine = refine && wantKey;
    u.epoch = epoch;
    const size_t bytes = u.keyframe ? c_.keyframeBytes : c_.frameBytes;
    if (u.keyframe) u.parameterSets = {{0x40, 0x01, 0x0c, 0x01}, {0x42, 0x01, 0x01, 0x01}, {0x44, 0x01, 0xc0}};
    u.sample.resize(4 + bytes);
    u.sample[0] = static_cast<uint8_t>(bytes >> 24);
    u.sample[1] = static_cast<uint8_t>(bytes >> 16);
    u.sample[2] = static_cast<uint8_t>(bytes >> 8);
    u.sample[3] = static_cast<uint8_t>(bytes);
    u.sample[4] = u.keyframe ? 0x26 : 0x02;  // IDR_W_RADL / TRAIL_R NAL header
    for (size_t i = 5; i < u.sample.size(); ++i) u.sample[i] = static_cast<uint8_t>(i * 31 + counter);
    ++counter;
    wantKey = refine = false;
    return u;
  }

  bool started = false, wantKey = true, refine = false;
  int64_t bitsPerSecond = 0;
  uint32_t epoch = 0;
  uint8_t counter = 0;

 private:
  const Config& c_;
};

class NoInput : public InputSink {
 public:
  void Pointer(int, int, uint8_t) override {}
  void Scroll(int, int, int, int) override {}
  void Key(uint32_t, bool) override {}
  void Text(const std::string&) override {}
  void Clipboard(const std::string&) override {}
  void ReleaseAll() override {}
};

// The session's socket, counting what leaves it by type.
class CountingLink : public udp::UdpLink {
 public:
  CountingLink(std::unique_ptr<udp::UdpLink> inner, Report* report, const Session* const* session)
      : inner_(std::move(inner)), report_(report), session_(session) {}
  uint16_t port() const override { return inner_->port(); }
  bool SendTo(const udp::Endpoint& to, const uint8_t* data, size_t size) override {
    udp::OuterHeader h;
    if (udp::DecodeOuterHeader(data, size, &h)) {
      if (h.type == udp::PacketType::kProbeAck) ++report_->probeAcksSent;
      const bool video = h.type == udp::PacketType::kVideoShard || h.type == udp::PacketType::kFecShard;
      if (video && *session_ && (*session_)->udpCounters().activations == 0) ++report_->videoDatagramsBeforeActivate;
    }
    return inner_->SendTo(to, data, size);
  }

 private:
  std::unique_ptr<udp::UdpLink> inner_;
  Report* report_;
  const Session* const* session_;
};

}  // namespace

bool Host::Start() {
  if (!listener_.Listen(0)) return false;
  thread_ = std::thread([this] { Serve(); });
  return true;
}

void Host::Join() {
  if (thread_.joinable()) thread_.join();
  listener_.Close();
}

void Host::Serve() {
  net::Socket s = listener_.Accept(10'000);
  if (!s.valid()) return;
  const int64_t start = probe::NowMicros();
  const int64_t end = start + int64_t{config_.seconds} * 1'000'000;

  // Pre-auth: the Hello with the token.
  p::Reader reader;
  reader.set_max_payload(p::kMaxPreAuthPayload);
  std::vector<p::ClientMessage> early;
  uint8_t buf[65536];
  while (early.empty() && probe::NowMicros() < start + 5'000'000 && !stop_) {
    const int n = s.Recv(buf, sizeof buf, 50);
    if (n == -1) continue;
    if (n <= 0 || reader.Feed(buf, static_cast<size_t>(n), &early) != p::ReadStatus::kOk) return;
  }
  const p::Hello* hello = early.empty() ? nullptr : std::get_if<p::Hello>(&early[0]);
  if (!hello || hello->token != config_.token || hello->version != p::kVersion) {
    const p::Bytes bye = p::Bye(p::ByeReason::kAuth, "auth");
    s.SendAll(bye.data(), bye.size());
    return;
  }
  const p::Hello h = *hello;
  early.erase(early.begin());
  reader.set_max_payload(p::kMaxPayload);
  const p::Bytes accepted = p::Accepted();
  s.SendAll(accepted.data(), accepted.size());
  report_.served = true;

  SyntheticVideo video(config_);
  NoInput input;
  std::mutex dgMu;
  std::deque<std::pair<std::vector<uint8_t>, udp::Endpoint>> datagrams;
  const Session* sessionPtr = nullptr;
  Session* live = nullptr;
  bool sendFailed = false;

  Session::Ports ports;
  ports.send = [&](p::Bytes b) {
    if (!s.SendAll(b.data(), b.size())) sendFailed = true;
    if (live) live->OnSent(b.size(), probe::NowMicros());
  };
  ports.close = [] {};
  ports.video = &video;
  ports.input = &input;
  ports.openUdp = [&]() -> std::unique_ptr<udp::UdpLink> {
    auto link = udp::OpenUdpLink(config_.udp, [&](std::vector<uint8_t> d, udp::Endpoint from) {
      std::lock_guard<std::mutex> lock(dgMu);
      datagrams.emplace_back(std::move(d), from);
    });
    if (!link) return nullptr;
    return std::make_unique<CountingLink>(std::move(link), &report_, &sessionPtr);
  };
  Session session(std::move(ports));
  sessionPtr = live = &session;

  session.Begin(h, DesktopState::kActive, probe::NowMicros(), early);
  const int64_t frameEvery = 1'000'000 / std::max(1, config_.fps);
  int64_t nextFrame = probe::NowMicros(), nextTick = nextFrame;
  bool clientLeft = false;
  while (!stop_ && !session.closed() && !clientLeft && !sendFailed) {
    int64_t now = probe::NowMicros();
    if (now >= end) break;
    // Wait for the client at most until the next frame, tick or paced datagram.
    int64_t due = std::min(nextFrame, nextTick);
    const int64_t udpDue = session.UdpDueMicros(now);
    if (udpDue >= 0) due = std::min(due, udpDue);
    const int waitMs = static_cast<int>(std::clamp<int64_t>((due - now) / 1000, 0, 5));
    const int n = s.Recv(buf, sizeof buf, waitMs);
    if (n == 0 || n == -2) {
      clientLeft = true;
      break;
    }
    now = probe::NowMicros();
    if (n > 0) {
      std::vector<p::ClientMessage> msgs;
      if (reader.Feed(buf, static_cast<size_t>(n), &msgs) != p::ReadStatus::kOk) break;
      for (const auto& m : msgs) session.OnMessage(m, now);
    }
    std::deque<std::pair<std::vector<uint8_t>, udp::Endpoint>> got;
    {
      std::lock_guard<std::mutex> lock(dgMu);
      got.swap(datagrams);
    }
    for (const auto& [d, from] : got) session.OnDatagram(d.data(), d.size(), from, now);
    if (now >= nextFrame) {
      nextFrame += frameEvery;
      if (nextFrame < now) nextFrame = now + frameEvery;
      if (video.started && session.Admit(now)) {
        const EncodedUnit u = video.Next(now);
        ++report_.framesEncoded;
        report_.keyframes += u.keyframe ? 1 : 0;
        session.OnFrame(u, now);
      }
    }
    session.PumpInput(now);
    session.PumpUdp(now);
    if (now >= nextTick) {
      session.Tick(now);
      nextTick = now + 16'000;
    }
  }
  report_.udp = session.udpCounters();
  session.Close();
  {
    std::lock_guard<std::mutex> lock(dgMu);
    datagrams.clear();
  }
  sessionPtr = live = nullptr;
}

}  // namespace shs::loopback
