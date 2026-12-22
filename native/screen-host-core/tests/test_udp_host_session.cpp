// shs::Session's UDP media path (docs/screen-protocol.md › UDP media) with a
// fake socket: UdpOffer only with a bound socket, HAS_FRAME_SEQ only for a
// client that speaks UDP, no video before the path token comes back
// (anti-amplification), the cut-over without an extra keyframe, fallback
// either way with a recovery keyframe only when frames went missing, Pause
// wiping the keys, inline metadata on keyframes and the UDP rate driving
// the encoder.
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "check.h"
#include "screen_host/session.h"
#include "screen_host/udp_session.h"

namespace {

namespace p = shs::proto;
namespace u = shs::udp;
using Bytes = std::vector<uint8_t>;

struct Msg {
  uint8_t type;
  Bytes payload;
};

struct FakeVideo : shs::VideoPipeline {
  int starts = 0, stops = 0, keyframes = 0, refines = 0;
  int64_t lastBps = 0;
  std::vector<int64_t> rates;
  shs::VideoStart Start(int, int, int64_t bps, int) override {
    ++starts;
    lastBps = bps;
    shs::VideoStart s;
    s.ok = true;
    s.width = 1280;
    s.height = 720;
    s.codec = shs::Codec::kHevc;
    return s;
  }
  void Stop() override { ++stops; }
  void RequestKeyframe() override { ++keyframes; }
  void SetRate(int64_t bps, int) override {
    lastBps = bps;
    rates.push_back(bps);
  }
  void Refine() override { ++refines; }
  bool SetRegion(const shs::RegionPlan*, uint32_t) override { return true; }
};

struct FakeInput : shs::InputSink {
  void Pointer(int, int, uint8_t) override {}
  void Scroll(int, int, int, int) override {}
  void Key(uint32_t, bool) override {}
  void Text(const std::string&) override {}
  void Clipboard(const std::string&) override {}
  void ReleaseAll() override {}
};

struct Sent {
  u::Endpoint to;
  Bytes data;
};

// What the fake socket did, kept after the link is gone.
struct LinkLog {
  std::vector<Sent> sent;
  int opened = 0, destroyed = 0;
};

class FakeLink : public u::UdpLink {
 public:
  FakeLink(LinkLog* log, uint16_t port) : log_(log), port_(port) { ++log_->opened; }
  ~FakeLink() override { ++log_->destroyed; }
  uint16_t port() const override { return port_; }
  bool SendTo(const u::Endpoint& to, const uint8_t* data, size_t size) override {
    log_->sent.push_back({to, Bytes(data, data + size)});
    return true;
  }

 private:
  LinkLog* log_;
  uint16_t port_;
};

u::Endpoint Client(uint16_t port = 50000) {
  u::Endpoint e;
  e.ip = {192, 0, 2, 7};
  e.ipLen = 4;
  e.port = port;
  return e;
}

struct Rig {
  FakeVideo video;
  FakeInput input;
  LinkLog link;
  std::vector<Msg> out;
  std::vector<size_t> unsent;  // sizes the transport has not reported yet
  bool udp = true;        // openUdp gives a socket
  uint8_t randomByte = 1; // the next "random" byte
  std::unique_ptr<shs::Session> session;

  Rig() { Make(); }
  void Make() {
    shs::Session::Ports ports;
    ports.send = [this](p::Bytes b) {
      unsent.push_back(b.size());
      out.push_back({b[0], Bytes(b.begin() + 5, b.end())});
    };
    ports.close = [] {};
    ports.video = &video;
    ports.input = &input;
    ports.openUdp = [this]() -> std::unique_ptr<u::UdpLink> {
      if (!udp) return nullptr;
      return std::make_unique<FakeLink>(&link, static_cast<uint16_t>(47320 + link.opened));
    };
    ports.random = [this](uint8_t* b, size_t n) {
      for (size_t i = 0; i < n; ++i) b[i] = randomByte++;
      return true;
    };
    session = std::make_unique<shs::Session>(std::move(ports));
  }
  // The transport sends everything queued.
  void Drain(int64_t now) {
    for (size_t n : unsent) session->OnSent(n, now);
    unsent.clear();
  }
  std::vector<uint8_t> Types() const {
    std::vector<uint8_t> t;
    for (const Msg& m : out) t.push_back(m.type);
    return t;
  }
  size_t Count(uint8_t type) const {
    size_t n = 0;
    for (const Msg& m : out) n += m.type == type;
    return n;
  }
  const Msg* Last(uint8_t type) const {
    for (auto it = out.rbegin(); it != out.rend(); ++it)
      if (it->type == type) return &*it;
    return nullptr;
  }
  size_t VideoDatagrams() const {
    size_t n = 0;
    for (const Sent& s : link.sent) {
      u::OuterHeader h;
      if (u::DecodeOuterHeader(s.data.data(), s.data.size(), &h) &&
          (h.type == u::PacketType::kVideoShard || h.type == u::PacketType::kFecShard))
        ++n;
    }
    return n;
  }
};

uint16_t Be16(const Bytes& b, size_t at) { return static_cast<uint16_t>((b[at] << 8) | b[at + 1]); }
uint32_t Be32(const Bytes& b, size_t at) {
  return (uint32_t{b[at]} << 24) | (uint32_t{b[at + 1]} << 16) | (uint32_t{b[at + 2]} << 8) | b[at + 3];
}
uint64_t Be64(const Bytes& b, size_t at) { return (uint64_t{Be32(b, at)} << 32) | Be32(b, at + 4); }

struct Offer {
  uint16_t version = 0, port = 0, maxPayload = 0;
  uint64_t sessionId = 0;
  uint8_t secret[32] = {};
  uint8_t flags = 0;
};

Offer ParseOffer(const Bytes& b) {
  Offer o;
  if (b.size() != 47) return o;
  o.version = Be16(b, 0);
  o.port = Be16(b, 2);
  o.sessionId = Be64(b, 4);
  std::memcpy(o.secret, b.data() + 12, 32);
  o.maxPayload = Be16(b, 44);
  o.flags = b[46];
  return o;
}

p::Hello Hello() { return p::Hello{1, std::string(64, 'a'), 0, 0}; }

shs::EncodedUnit Unit(int64_t capture, bool key, size_t bytes = 600, Bytes sps = {}) {
  shs::EncodedUnit u;
  u.captureMicros = capture;
  u.encodedMicros = capture + 2'000;
  u.keyframe = key;
  if (!sps.empty()) u.parameterSets = {sps, {0x44, 1}};
  u.sample.assign(4 + bytes, 0x11);
  u.sample[0] = static_cast<uint8_t>(bytes >> 24);
  u.sample[1] = static_cast<uint8_t>(bytes >> 16);
  u.sample[2] = static_cast<uint8_t>(bytes >> 8);
  u.sample[3] = static_cast<uint8_t>(bytes);
  u.sample[4] = key ? 0x26 : 0x02;
  return u;
}

// The client's side of a probe: PROBE_REQ in, the one PROBE_ACK out.
struct Probed {
  std::unique_ptr<u::ClientSession> client;
  Offer offer;
  uint64_t nonce = 0x0102030405060708ull;
  uint32_t token = 0;
  bool ok = false;
};

Probed Probe(Rig& r, int64_t now, uint16_t clientPort = 50000) {
  Probed pr;
  const Msg* m = r.Last(0x90);
  if (!m) return pr;
  pr.offer = ParseOffer(m->payload);
  pr.client = std::make_unique<u::ClientSession>(pr.offer.secret, pr.offer.sessionId);
  uint8_t dg[u::kMaxDatagram];
  const size_t n = pr.client->MakeProbe(pr.nonce, now, dg);
  const size_t before = r.link.sent.size();
  r.session->OnDatagram(dg, n, Client(clientPort), now);
  if (r.link.sent.size() != before + 1) return pr;
  const Sent& ack = r.link.sent.back();
  if (pr.client->Receive(ack.data.data(), ack.data.size(), now + 1000) != u::ClientSession::Event::kProbeAck)
    return pr;
  pr.token = pr.client->probeAck()->pathToken;
  pr.ok = true;
  return pr;
}

// Begins a session, sends one keyframe over SSH and opts in to frame_seq.
void BeginAware(Rig& r) {
  r.session->Begin(Hello(), shs::DesktopState::kActive, 0);
  r.session->OnMessage(p::TcpMediaFeedback{0, 0, 0, 0}, 1'000);
  r.session->OnFrame(Unit(10'000, true, 2000, {0x42, 1}), 12'000);
}

TEST(UdpNoOfferWithoutASocket) {
  for (int variant = 0; variant < 2; ++variant) {
    Rig r;
    if (variant == 0) {
      r.udp = false;  // openUdp returns null (bind failed, or the ticket had no bindIp)
    } else {
      shs::Session::Ports ports;
      ports.send = [&r](p::Bytes b) { r.out.push_back({b[0], Bytes(b.begin() + 5, b.end())}); };
      ports.video = &r.video;
      ports.input = &r.input;
      r.session = std::make_unique<shs::Session>(std::move(ports));  // no openUdp at all
    }
    r.session->Begin(Hello(), shs::DesktopState::kActive, 0);
    r.session->OnFrame(Unit(10, true, 100, {0x42, 1}), 20);
    CHECK(r.Count(0x90) == 0);
    CHECK(!r.session->udpCounters().offered);
    // The 1.3.1 VideoFrame: u64 capture, u8 flags (keyframe only), sample.
    const Msg* f = r.Last(0x83);
    CHECK(f && f->payload[8] == p::kFrameKeyframe && f->payload.size() == 9 + 104);
  }
}

TEST(UdpOfferFollowsWelcomeAndFrameSeqWaitsForTheClient) {
  Rig r;
  r.session->Begin(Hello(), shs::DesktopState::kActive, 0);
  CHECK((r.Types() == std::vector<uint8_t>{0x80, 0x90, 0x85}));
  const Offer o = ParseOffer(r.out[1].payload);
  CHECK(r.out[1].payload.size() == 47);
  CHECK(o.version == 1 && o.port == 47320 && o.maxPayload == 1200 && o.flags == p::kUdpOfferFrameSeq);
  CHECK(o.sessionId != 0);
  CHECK(r.link.opened == 1 && r.session->udpCounters().offered);
  // A client that does not answer (1.3.1) keeps getting the old VideoFrame.
  r.session->OnFrame(Unit(10, true, 100, {0x42, 1}), 20);
  r.session->OnFrame(Unit(20, false, 100), 30);
  CHECK(r.Last(0x83)->payload[8] == 0 && r.Last(0x83)->payload.size() == 9 + 104);
  // Once it speaks UDP control, frames carry the shared frame_seq (counted
  // from the first frame of the session).
  r.session->OnMessage(p::TcpMediaFeedback{2, 208, 100, 0}, 40);
  r.session->OnFrame(Unit(30, false, 100), 50);
  const Bytes& f = r.Last(0x83)->payload;
  CHECK(f[8] == p::kFrameHasSeq);
  CHECK(Be32(f, 9) == 3);
  CHECK(f.size() == 13 + 104);
  CHECK(r.session->udpCounters().frameSeq && r.session->udpCounters().lastFrameSeq == 3);
}

TEST(UdpAntiAmplificationNoVideoBeforeThePathToken) {
  Rig r;
  BeginAware(r);
  const Offer o = ParseOffer(r.Last(0x90)->payload);
  // Garbage and a datagram sealed with other keys: no answer at all.
  Bytes junk(100, 0x53);
  r.session->OnDatagram(junk.data(), junk.size(), Client(), 20'000);
  uint8_t other[32] = {9};
  u::ClientSession stranger(other, o.sessionId);
  uint8_t dg[u::kMaxDatagram];
  size_t n = stranger.MakeProbe(1, 20'000, dg);
  r.session->OnDatagram(dg, n, Client(), 20'000);
  CHECK(r.link.sent.empty());
  // A valid probe gets exactly one PROBE_ACK of the same size; its replay none.
  u::ClientSession client(o.secret, o.sessionId);
  n = client.MakeProbe(77, 30'000, dg);
  r.session->OnDatagram(dg, n, Client(), 30'000);
  r.session->OnDatagram(dg, n, Client(), 30'500);
  CHECK(r.link.sent.size() == 1);
  CHECK(r.link.sent.size() == 1 && r.link.sent[0].data.size() == n && r.link.sent[0].to == Client());
  CHECK(r.session->udpCounters().probeAcks == 1);
  // Frames keep going over SSH; nothing but that ack ever went to the address.
  for (int i = 0; i < 5; ++i) {
    r.session->OnFrame(Unit(40'000 + i * 16'000, false, 5000), 41'000 + i * 16'000);
    r.session->PumpUdp(42'000 + i * 16'000);
  }
  CHECK(r.VideoDatagrams() == 0);
  CHECK(r.Count(0x83) == 6);
  // UdpActivate with a wrong token or session id is refused: still nothing.
  CHECK(client.Receive(r.link.sent[0].data.data(), r.link.sent[0].data.size(), 31'000) ==
        u::ClientSession::Event::kProbeAck);
  const uint32_t token = client.probeAck()->pathToken;
  r.session->OnMessage(p::UdpActivate{o.sessionId, 1, 77, token ^ 1}, 130'000);
  r.session->OnMessage(p::UdpActivate{o.sessionId + 1, 1, 77, token}, 130'000);
  r.session->OnMessage(p::UdpActivate{o.sessionId, 1, 78, token}, 130'000);
  r.session->OnFrame(Unit(140'000, false, 5000), 141'000);
  r.session->PumpUdp(150'000);
  CHECK(r.VideoDatagrams() == 0);
  CHECK(!r.session->udpCounters().active && r.session->udpCounters().refusedActivations == 3);
}

TEST(UdpActivateCutsOverWithoutAnExtraKeyframe) {
  Rig r;
  BeginAware(r);
  Probed pr = Probe(r, 20'000);
  CHECK(pr.ok);
  if (!pr.ok) return;
  r.session->OnFrame(Unit(30'000, false, 800), 31'000);  // frame 2 over SSH
  const size_t tcpFrames = r.Count(0x83);
  const int keyframesBefore = r.video.keyframes;
  r.session->OnMessage(p::UdpActivate{pr.offer.sessionId, 1, pr.nonce, pr.token}, 40'000);
  CHECK(r.session->udpCounters().active);
  // Frames 3..6 go over UDP only, starting right after the last SSH frame.
  int64_t now = 50'000;
  for (int i = 0; i < 4; ++i, now += 16'000) {
    r.session->OnFrame(Unit(now - 2'000, false, 3000), now);
    for (int64_t t = now; t < now + 16'000; t += 500) r.session->PumpUdp(t);
  }
  CHECK(r.Count(0x83) == tcpFrames);
  CHECK(r.video.keyframes == keyframesBefore);  // no extra IDR for the switch
  CHECK(r.VideoDatagrams() >= 12);
  // Every datagram goes to the validated address and opens with the keys.
  for (size_t i = 1; i < r.link.sent.size(); ++i) {  // [0] is the PROBE_ACK the client already took
    const Sent& s = r.link.sent[i];
    CHECK(s.to == Client());
    CHECK(pr.client->Receive(s.data.data(), s.data.size(), now) != u::ClientSession::Event::kDropped);
  }
  CHECK(pr.client->reassembler().newestFrame() == 6);
  CHECK(r.session->udpCounters().framesUdp == 4);
  CHECK(r.session->udpCounters().lastFrameSeq == 6);
}

TEST(UdpClientDeactivateWithAGapAsksForOneRecoveryKeyframe) {
  Rig r;
  BeginAware(r);
  Probed pr = Probe(r, 20'000);
  if (!pr.ok) {
    CHECK(pr.ok);
    return;
  }
  r.session->OnMessage(p::UdpActivate{pr.offer.sessionId, 1, pr.nonce, pr.token}, 30'000);
  for (int i = 0; i < 3; ++i) r.session->OnFrame(Unit(40'000 + i * 16'000, false, 1000), 41'000 + i * 16'000);
  // frames 2..4 went over UDP; the client decoded up to 2 only.
  const int before = r.video.keyframes;
  const size_t tcp = r.Count(0x83);
  r.session->OnMessage(p::UdpDeactivate{pr.offer.sessionId, 2, static_cast<uint8_t>(p::UdpReason::kTimeout)},
                       100'000);
  CHECK(!r.session->udpCounters().active && r.session->udpCounters().fallbacks == 1);
  CHECK(r.video.keyframes == before + 1);
  CHECK(r.session->udpCounters().recoveryKeyframes == 1);
  r.session->OnFrame(Unit(110'000, true, 1000), 111'000);
  CHECK(r.Count(0x83) == tcp + 1);
  const Bytes& f = r.Last(0x83)->payload;
  CHECK(f[8] == (p::kFrameKeyframe | p::kFrameHasSeq) && Be32(f, 9) == 5);
  CHECK(r.Count(0x91) == 0);  // the client said it; the host does not echo it
}

TEST(UdpClientDeactivateWithoutAGapNeedsNoKeyframe) {
  Rig r;
  BeginAware(r);
  Probed pr = Probe(r, 20'000);
  if (!pr.ok) {
    CHECK(pr.ok);
    return;
  }
  r.session->OnMessage(p::UdpActivate{pr.offer.sessionId, 1, pr.nonce, pr.token}, 30'000);
  r.session->OnFrame(Unit(40'000, false, 1000), 41'000);  // frame 2 over UDP
  const int before = r.video.keyframes;
  r.session->OnMessage(
      p::UdpDeactivate{pr.offer.sessionId, 2, static_cast<uint8_t>(p::UdpReason::kUserSshOnly)}, 60'000);
  CHECK(r.video.keyframes == before);
  r.session->OnFrame(Unit(70'000, false, 1000), 71'000);
  CHECK(Be32(r.Last(0x83)->payload, 9) == 3);
}

TEST(UdpHostFallsBackAfter600MsWithoutFeedback) {
  Rig r;
  BeginAware(r);
  Probed pr = Probe(r, 20'000);
  if (!pr.ok) {
    CHECK(pr.ok);
    return;
  }
  r.session->OnMessage(p::UdpActivate{pr.offer.sessionId, 1, pr.nonce, pr.token}, 30'000);
  int64_t now = 30'000;
  int64_t fellBackAt = -1;
  for (; now < 2'000'000; now += 16'000) {
    r.session->OnFrame(Unit(now - 1'000, false, 1000), now);
    r.session->PumpUdp(now);
    r.session->Tick(now);
    if (!r.session->udpCounters().active) {
      fellBackAt = now;
      break;
    }
  }
  CHECK(fellBackAt > 0);
  CHECK(fellBackAt - 30'000 >= 600'000 && fellBackAt - 30'000 <= 650'000);
  const Msg* d = r.Last(0x91);
  CHECK(d && d->payload.size() == 13);
  if (d) {
    CHECK(Be64(d->payload, 0) == pr.offer.sessionId);
    CHECK(d->payload[12] == static_cast<uint8_t>(p::UdpReason::kTimeout));
  }
  CHECK(r.video.keyframes >= 1);  // frames went out that nobody confirmed
  // The next frame is on SSH; the session is still up.
  const size_t tcp = r.Count(0x83);
  r.session->OnFrame(Unit(now + 10'000, true, 1000), now + 12'000);
  CHECK(r.Count(0x83) == tcp + 1 && !r.session->closed());
}

TEST(UdpFeedbackKeepsThePathAndReactivationWorksAfterFallback) {
  Rig r;
  BeginAware(r);
  Probed pr = Probe(r, 20'000);
  if (!pr.ok) {
    CHECK(pr.ok);
    return;
  }
  r.session->OnMessage(p::UdpActivate{pr.offer.sessionId, 1, pr.nonce, pr.token}, 30'000);
  size_t seen = r.link.sent.size();
  int64_t now = 30'000;
  for (; now < 1'500'000; now += 16'000) {
    r.session->OnFrame(Unit(now - 1'000, false, 1000), now);
    for (int64_t t = now; t < now + 16'000; t += 1'000) r.session->PumpUdp(t);
    r.session->Tick(now);
    for (; seen < r.link.sent.size(); ++seen)
      pr.client->Receive(r.link.sent[seen].data.data(), r.link.sent[seen].data.size(), now);
    pr.client->TakeDecodable(now);
    uint8_t fb[u::kMaxDatagram];
    const size_t n = pr.client->MakeFeedback(now, 10, fb);
    r.session->OnDatagram(fb, n, Client(), now);
  }
  CHECK(r.session->udpCounters().active && r.session->udpCounters().fallbacks == 0);
  // The client goes back to SSH, then probes again and comes back: the host
  // takes it (its watchdog starts over) and keeps it up with feedback.
  r.session->OnMessage(p::UdpDeactivate{pr.offer.sessionId, r.session->udpCounters().lastFrameSeq,
                                        static_cast<uint8_t>(p::UdpReason::kPathChange)},
                       now);
  CHECK(!r.session->udpCounters().active);
  uint8_t dg[u::kMaxDatagram];
  const size_t n = pr.client->MakeProbe(99, now + 1'000, dg);
  const size_t before = r.link.sent.size();
  r.session->OnDatagram(dg, n, Client(50001), now + 1'000);
  CHECK(r.link.sent.size() == before + 1);
  pr.client->Receive(r.link.sent.back().data.data(), r.link.sent.back().data.size(), now + 2'000);
  seen = r.link.sent.size();
  r.session->OnMessage(p::UdpActivate{pr.offer.sessionId, 2, 99, pr.client->probeAck()->pathToken}, now + 3'000);
  CHECK(r.session->udpCounters().active && r.session->udpCounters().activations == 2);
  const int64_t back = now + 3'000;
  for (now = back; now < back + 300'000; now += 16'000) {
    r.session->OnFrame(Unit(now - 1'000, false, 1000), now);
    r.session->PumpUdp(now + 8'000);
    r.session->Tick(now);
  }
  CHECK(r.session->udpCounters().active);  // 300 ms < 600 ms: not stale from before
  CHECK(r.link.sent.back().to == Client(50001));
}

TEST(UdpPauseClosesTheSocketAndResumeOffersFreshKeys) {
  Rig r;
  BeginAware(r);
  const Offer first = ParseOffer(r.Last(0x90)->payload);
  Probed pr = Probe(r, 20'000);
  if (!pr.ok) {
    CHECK(pr.ok);
    return;
  }
  r.session->OnMessage(p::UdpActivate{first.sessionId, 1, pr.nonce, pr.token}, 30'000);
  r.session->OnMessage(p::Pause{}, 40'000);
  CHECK(r.link.destroyed == 1);
  CHECK(!r.session->udpCounters().offered && !r.session->udpCounters().active);
  // A probe now reaches nobody (the socket is gone; nothing answers).
  r.session->OnMessage(p::Resume{}, 2'000'000);
  CHECK(r.link.opened == 2 && r.Count(0x90) == 2);
  const Offer second = ParseOffer(r.Last(0x90)->payload);
  CHECK(second.sessionId != first.sessionId);
  CHECK(std::memcmp(second.secret, first.secret, 32) != 0);
  CHECK(second.port == 47321);
  // The resume keyframe goes over SSH with the next frame_seq.
  r.session->OnFrame(Unit(2'010'000, true, 1000, {0x42, 1}), 2'012'000);
  CHECK(Be32(r.Last(0x83)->payload, 9) == 2);
  // Closing the session closes the socket too.
  r.session->Close();
  CHECK(r.link.destroyed == 2);
}

TEST(UdpKeyframeCarriesInlineMetaWhenRegionOrFormatMoved) {
  Rig r;
  BeginAware(r);
  Probed pr = Probe(r, 20'000);
  if (!pr.ok) {
    CHECK(pr.ok);
    return;
  }
  r.session->OnMessage(p::UdpActivate{pr.offer.sessionId, 1, pr.nonce, pr.token}, 30'000);
  // A region change: Region goes over SSH, the new encoder's keyframe over
  // UDP with Region and VideoFormat inline (epochs 1 and 1).
  r.session->OnMessage(p::RegionRequest{100, 100, 640, 360}, 40'000);
  CHECK(r.Count(0x8B) == 1);
  shs::EncodedUnit key = Unit(50'000, true, 2000, {0x42, 9});
  key.epoch = 1;  // the new encoder's
  r.session->OnFrame(key, 52'000);
  CHECK(r.Last(0x82) && r.Last(0x82) == &r.out.back());  // VideoFormat mirrored on SSH, no frame there
  size_t seen = 0;
  for (int64_t t = 52'000; t < 100'000; t += 500) r.session->PumpUdp(t);
  for (; seen < r.link.sent.size(); ++seen)
    pr.client->Receive(r.link.sent[seen].data.data(), r.link.sent[seen].data.size(), 100'000);
  // The client never saw frame 1's predecessor gap: frame 1 came over SSH.
  auto frames = pr.client->TakeDecodable(100'000);
  bool sawMeta = false;
  for (const auto& f : frames) {
    if (f.frameSeq != 2) continue;
    CHECK(f.flags & u::kFlagInlineMeta);
    CHECK(f.formatEpoch == 2 && f.regionEpoch == 1);
    auto view = u::SplitFrameEnvelope(f.flags, f.envelope.data(), f.envelope.size());
    CHECK(view && view->meta);
    if (view && view->meta) {
      sawMeta = true;
      CHECK(view->meta->regionX != 0 || view->meta->regionW != 0);
      CHECK(view->meta->parameterSets.size() == 2 && view->meta->parameterSets[0] == (Bytes{0x42, 9}));
    }
  }
  CHECK(sawMeta);
  // A P-frame after it carries no metadata.
  shs::EncodedUnit next = Unit(110'000, false, 500);
  next.epoch = 1;
  r.session->OnFrame(next, 112'000);
  for (int64_t t = 112'000; t < 140'000; t += 500) r.session->PumpUdp(t);
  for (; seen < r.link.sent.size(); ++seen)
    pr.client->Receive(r.link.sent[seen].data.data(), r.link.sent[seen].data.size(), 140'000);
  for (const auto& f : pr.client->TakeDecodable(140'000)) {
    if (f.frameSeq == 3) CHECK(!(f.flags & u::kFlagInlineMeta));
  }
}

TEST(UdpRateDrivesTheEncoderAndLossStopsRefines) {
  for (const bool lossy : {false, true}) {
    Rig r;
    BeginAware(r);
    Probed pr = Probe(r, 20'000);
    if (!pr.ok) {
      CHECK(pr.ok);
      return;
    }
    r.session->OnMessage(p::UdpActivate{pr.offer.sessionId, 1, pr.nonce, pr.token}, 30'000);
    r.session->Tick(31'000);
    // The encoder now follows the UDP controller (2 Mbps start, less FEC).
    CHECK(r.session->udpCounters().encoderTargetBps > 0);
    CHECK(r.video.lastBps == r.session->udpCounters().encoderTargetBps);
    CHECK(r.video.lastBps < 2'000'000);
    // 5 % loss for 800 ms turns the refine boost off: a still screen then
    // gets no refine. Without loss it gets one.
    size_t seen = 0;
    int64_t now = 40'000;
    for (int i = 0; i < 40; ++i, now += 20'000) {
      r.session->OnFrame(Unit(now - 1'000, false, 1000), now);
      r.session->OnPicture(0.5, now);
      for (int64_t t = now; t < now + 20'000; t += 1'000) r.session->PumpUdp(t);
      for (; seen < r.link.sent.size(); ++seen) {
        if (lossy && seen % 20 == 0) continue;  // the client loses every 20th datagram
        pr.client->Receive(r.link.sent[seen].data.data(), r.link.sent[seen].data.size(), now);
      }
      pr.client->TakeDecodable(now);
      uint8_t fb[u::kMaxDatagram];
      const size_t n = pr.client->MakeFeedback(now, 10, fb);
      r.session->OnDatagram(fb, n, Client(), now);
      r.session->Tick(now);
      r.Drain(now);
    }
    const int refines = r.video.refines;
    // Still for 400 ms (feedback keeps coming): a refine is due.
    for (int64_t t = now; t <= now + 400'000; t += 20'000) {
      if ((t - now) % 100'000 == 0) {
        uint8_t fb[u::kMaxDatagram];
        const size_t n = pr.client->MakeFeedback(t, 10, fb);
        r.session->OnDatagram(fb, n, Client(), t);
      }
      r.session->Tick(t);
    }
    CHECK(r.video.refines == refines + (lossy ? 0 : 1));
  }
}

TEST(UdpTcpMediaFeedbackHoldsBackTheSshBacklog) {
  Rig r;
  r.session->Begin(Hello(), shs::DesktopState::kActive, 0);
  // 1 MB of video went over SSH and the transport took it all, but the
  // client says it received none of it: the next picture waits.
  r.session->OnMessage(p::TcpMediaFeedback{0, 0, 0, 0}, 1'000);
  r.session->OnFrame(Unit(10'000, true, 1'000'000, {0x42, 1}), 12'000);
  r.Drain(13'000);
  CHECK(!r.session->Admit(200'000));
  // Once it caught up, pictures are admitted again.
  r.session->OnMessage(p::TcpMediaFeedback{1, 1'000'004, 8000, 0}, 210'000);
  CHECK(r.session->Admit(300'000));
}

}  // namespace
