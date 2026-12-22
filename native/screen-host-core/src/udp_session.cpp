#include "screen_host/udp_session.h"

#include <algorithm>

namespace shs::udp {

namespace {
constexpr int64_t kRxWindowUs = 500'000;
constexpr int64_t kRepeatNackUs = 10'000;
}  // namespace

HostSession::HostSession(const uint8_t masterSecret[kKeySize], uint64_t sessionId, UdpRateConfig rate)
    : keys_(DeriveSessionKeys(masterSecret, sessionId)),
      channel_(std::make_unique<SecureChannel>(keys_, sessionId, SecureChannel::Side::kHost)),
      rate_(rate),
      pacer_(rate_.totalWireBps()) {}

HostSession::~HostSession() { Close(); }

void HostSession::Close() {
  closed_ = true;
  validated_ = false;
  keys_.Wipe();
  channel_->Wipe();
  pacer_.Clear();
  probe_ = PendingProbe{};
}

HostSession::Event HostSession::Receive(const uint8_t* data, size_t len, const Endpoint& from, int64_t nowUs,
                                        std::vector<uint8_t>* reply) {
  if (reply) reply->clear();
  if (closed_) return Event::kDropped;
  OuterHeader h;
  uint8_t inner[kMaxInner];
  size_t innerLen = 0;
  if (channel_->Open(data, len, &h, inner, &innerLen) != SecureChannel::OpenResult::kOk) {
    ++dropped_;
    return Event::kDropped;
  }
  switch (h.type) {
    case PacketType::kProbeReq: {
      const auto req = DecodeProbeReq(inner, innerLen);
      if (!req || !reply) break;
      ProbeAck ack;
      ack.probeNonce = req->probeNonce;
      ack.clientMonoUs = req->clientMonoUs;
      ack.hostMonoUs = static_cast<uint64_t>(nowUs);
      ack.pathToken = PathToken(keys_.token, from.ip.data(), from.ipLen, from.port, req->probeNonce);
      probe_ = PendingProbe{true, from, req->probeNonce, ack.pathToken};
      if (h.generation != channel_->generation()) channel_->SetGeneration(h.generation);
      const auto body = EncodeProbeAck(ack);
      reply->resize(kMaxDatagram);
      const size_t n = channel_->Seal(PacketType::kProbeAck, body.data(), body.size(), reply->data());
      reply->resize(n);
      return n ? Event::kProbe : Event::kDropped;
    }
    case PacketType::kMediaFeedback: {
      const auto fb = DecodeMediaFeedback(inner, innerLen);
      if (!fb) break;
      OnFeedback(*fb, nowUs);
      return Event::kFeedback;
    }
    case PacketType::kHeartbeat: {
      const auto hb = DecodeHeartbeat(inner, innerLen);
      if (!hb) break;
      lastPeerMonoUs_ = hb->senderMonoUs;
      return Event::kHeartbeat;
    }
    default:
      break;
  }
  ++dropped_;
  return Event::kDropped;
}

void HostSession::OnFeedback(const MediaFeedback& fb, int64_t nowUs) {
  if (closed_) return;
  RateFeedback rf;
  rf.owdUs = fb.owdUs;
  rf.hasOwd = fb.lastCompleteFrameSeq != 0 || fb.owdUs != 0;
  rf.receivedBps = static_cast<int64_t>(fb.receivedKbps) * 1000;
  rf.loss = fb.lossQ16 / 65535.0;
  rf.sshRttMs = fb.sshRttMs;
  rf.ackSeq = fb.ackSeq;
  rate_.OnFeedback(nowUs, rf);
  if (fb.sshRttMs) lastRttMs_ = fb.sshRttMs;
  if (static_cast<int32_t>(fb.lastDecodedFrameSeq - lastDecoded_) > 0) lastDecoded_ = fb.lastDecodedFrameSeq;
  pacer_.SetTargetBps(rate_.totalWireBps());
  pacer_.SetAckedReceiveBps(rf.receivedBps);
  if (fb.flags & kFeedbackKeyframeRequest) keyframeAsked_ = true;
  // Retransmissions jump the queue, in the order they were asked for.
  for (auto it = fb.nacks.rbegin(); it != fb.nacks.rend(); ++it) {
    const ShardPacket* p = ring_.Find(it->frameSeq, it->blockIdx, it->shardIdx);
    if (!p) continue;
    PacedPacket out;
    out.type = p->type;
    out.inner = p->inner;
    out.keyframe = false;
    pacer_.Enqueue(std::move(out), true);
    ++retransmitted_;
  }
}

bool HostSession::Activate(uint64_t probeNonce, uint32_t pathToken) {
  if (closed_ || !probe_.valid || probe_.nonce != probeNonce) return false;
  uint8_t a[4] = {static_cast<uint8_t>(pathToken >> 24), static_cast<uint8_t>(pathToken >> 16),
                  static_cast<uint8_t>(pathToken >> 8), static_cast<uint8_t>(pathToken)};
  uint8_t b[4] = {static_cast<uint8_t>(probe_.token >> 24), static_cast<uint8_t>(probe_.token >> 16),
                  static_cast<uint8_t>(probe_.token >> 8), static_cast<uint8_t>(probe_.token)};
  if (!ConstantTimeEqual(a, b, 4)) return false;
  peer_ = probe_.from;
  if (!validated_) rate_.RestartWatchdog();
  validated_ = true;
  return true;
}

void HostSession::Deactivate() {
  validated_ = false;
  pacer_.Clear();
  rate_.RestartWatchdog();
}

bool HostSession::SubmitFrame(const FrameInfo& frame, const uint8_t* envelope, size_t len, int64_t /*nowUs*/) {
  if (closed_ || !validated_) return false;
  const bool key = (frame.flags & kFlagKeyframe) != 0;
  auto shards = Packetize(frame, envelope, len, rate_.Fec(key));
  if (shards.empty()) return false;
  for (auto& s : shards) {
    if (s.type == PacketType::kVideoShard) ring_.Store(s);
    PacedPacket p;
    p.type = s.type;
    p.inner = std::move(s.inner);
    p.keyframe = key;
    pacer_.Enqueue(std::move(p));
  }
  return true;
}

size_t HostSession::Poll(int64_t nowUs, uint8_t* out) {
  if (closed_ || !validated_) return 0;
  PacedPacket p;
  if (!pacer_.Pop(nowUs, &p)) return 0;
  if (p.type == PacketType::kVideoShard || p.type == PacketType::kFecShard)
    StampSendMicros(p.inner.data(), static_cast<uint32_t>(nowUs));
  const uint64_t seq = channel_->nextSeq();
  const size_t n = channel_->Seal(p.type, p.inner.data(), p.inner.size(), out);
  if (n) rate_.OnSent(nowUs, seq, static_cast<uint32_t>(n));
  return n;
}

int64_t HostSession::NextSendUs(int64_t nowUs) {
  if (closed_ || !validated_) return -1;
  return pacer_.NextSendUs(nowUs);
}

size_t HostSession::MakeHeartbeat(int64_t nowUs, uint8_t* out) {
  if (closed_ || !validated_) return 0;
  Heartbeat hb;
  hb.senderMonoUs = static_cast<uint64_t>(nowUs);
  hb.echoedPeerMonoUs = lastPeerMonoUs_;
  const auto body = EncodeHeartbeat(hb);
  return channel_->Seal(PacketType::kHeartbeat, body.data(), body.size(), out);
}

void HostSession::Tick(int64_t nowUs) {
  if (closed_ || !validated_) return;
  rate_.Tick(nowUs);
  pacer_.SetTargetBps(rate_.totalWireBps());
}

bool HostSession::TakeKeyframeRequest(int64_t nowUs) {
  if (!keyframeAsked_) return false;
  const int64_t interval = std::max<int64_t>(250'000, 2'000LL * lastRttMs_);
  if (nowUs - lastKeyframeUs_ < interval) return false;
  keyframeAsked_ = false;
  lastKeyframeUs_ = nowUs;
  return true;
}

ClientSession::ClientSession(const uint8_t masterSecret[kKeySize], uint64_t sessionId)
    : keys_(DeriveSessionKeys(masterSecret, sessionId)),
      channel_(std::make_unique<SecureChannel>(keys_, sessionId, SecureChannel::Side::kClient)) {
  SetRttMs(rttMs_);
}

ClientSession::~ClientSession() {
  keys_.Wipe();
  channel_->Wipe();
}

int64_t ClientSession::ExpireUs() const {
  // With NACKs: room for a request, one retry after 1.5 x RTT + 20 ms and its
  // answer. Without: min(30 ms, RTT / 2 + 8 ms), as the reorder deadline.
  if (rttMs_ <= 120) return 3'000LL * rttMs_ + 60'000;
  return std::min<int64_t>(30'000, 500LL * rttMs_ + 8'000);
}

void ClientSession::SetRttMs(int ms) {
  rttMs_ = std::max(1, ms);
  gate_.SetReorderDeadline(ExpireUs());
}

size_t ClientSession::MakeProbe(uint64_t probeNonce, int64_t nowUs, uint8_t* out) {
  ProbeReq req;
  req.probeNonce = probeNonce;
  req.clientMonoUs = static_cast<uint64_t>(nowUs);
  const auto body = EncodeProbeReq(req);
  return channel_->Seal(PacketType::kProbeReq, body.data(), body.size(), out);
}

ClientSession::Event ClientSession::Receive(const uint8_t* data, size_t len, int64_t nowUs) {
  OuterHeader h;
  uint8_t inner[kMaxInner];
  size_t innerLen = 0;
  const auto r = channel_->Open(data, len, &h, inner, &innerLen);
  if (r != SecureChannel::OpenResult::kOk) {
    if (r == SecureChannel::OpenResult::kForged) ++forged_;
    return Event::kDropped;
  }
  loss_.OnPacket(h.seq);
  rxLog_.emplace_back(nowUs, len);
  switch (h.type) {
    case PacketType::kProbeAck: {
      const auto ack = DecodeProbeAck(inner, innerLen);
      if (!ack) return Event::kDropped;
      probeAck_ = ack;
      return Event::kProbeAck;
    }
    case PacketType::kVideoShard:
    case PacketType::kFecShard: {
      const auto sh = DecodeShardHeader(inner, innerLen);
      if (!sh || !reasm_.OnShard(inner, innerLen, nowUs)) return Event::kDropped;
      haveShard_ = true;
      lastShardSendMicros_ = sh->sendMicros;
      lastShardArrivalUs_ = nowUs;
      return Event::kShard;
    }
    case PacketType::kHeartbeat:
      return DecodeHeartbeat(inner, innerLen) ? Event::kHeartbeat : Event::kDropped;
    default:
      return Event::kDropped;
  }
}

void ClientSession::Collect(int64_t nowUs) {
  for (auto& f : reasm_.TakeCompleted()) {
    if (static_cast<int32_t>(f.frameSeq - lastComplete_) > 0) lastComplete_ = f.frameSeq;
    gate_.Push(std::move(f), nowUs);
  }
  for (uint32_t seq : reasm_.Expire(nowUs, ExpireUs())) {
    gate_.MarkLost(seq);
    ++lostFrames_;
  }
}

std::vector<CompletedFrame> ClientSession::TakeDecodable(int64_t nowUs) {
  Collect(nowUs);
  return gate_.Drain(nowUs, [this](uint32_t seq) { return reasm_.InProgress(seq); });
}

bool ClientSession::HasUrgentFeedback(int64_t nowUs) {
  for (const auto& [e, sentUs] : repeatNacks_)
    if (nowUs - sentUs >= kRepeatNackUs && reasm_.StillMissing(e)) return true;
  auto more = reasm_.CollectNacks(nowUs, rttMs_, kMaxNacks - std::min(kMaxNacks, pendingNacks_.size()));
  pendingNacks_.insert(pendingNacks_.end(), more.begin(), more.end());
  return !pendingNacks_.empty();
}

size_t ClientSession::MakeFeedback(int64_t nowUs, int sshRttMs, uint8_t* out) {
  if (sshRttMs > 0) SetRttMs(sshRttMs);
  Collect(nowUs);
  HasUrgentFeedback(nowUs);
  MediaFeedback f;
  f.lastDecodedFrameSeq = gate_.lastDecoded();
  f.lastCompleteFrameSeq = lastComplete_;
  // Receive rate over the last 500 ms.
  while (rxLogHead_ < rxLog_.size() && rxLog_[rxLogHead_].first < nowUs - kRxWindowUs) ++rxLogHead_;
  if (rxLogHead_ > 4096) {
    rxLog_.erase(rxLog_.begin(), rxLog_.begin() + static_cast<std::ptrdiff_t>(rxLogHead_));
    rxLogHead_ = 0;
  }
  uint64_t bytes = 0;
  for (size_t i = rxLogHead_; i < rxLog_.size(); ++i) bytes += rxLog_[i].second;
  f.receivedKbps = static_cast<uint32_t>(bytes * 8 * 1'000'000 / kRxWindowUs / 1000);
  f.owdUs = haveShard_ ? static_cast<int32_t>(static_cast<uint32_t>(lastShardArrivalUs_) - lastShardSendMicros_) : 0;
  f.lossQ16 = static_cast<uint16_t>(std::clamp(loss_.Take(), 0.0, 1.0) * 65535.0 + 0.5);
  f.sshRttMs = static_cast<uint16_t>(std::clamp(sshRttMs, 0, 65535));
  f.ackSeq = static_cast<uint32_t>(channel_->highestReceived());
  if (gate_.KeyframeRequestDue(nowUs, rttMs_)) f.flags |= kFeedbackKeyframeRequest;
  // Feedback is not acknowledged, so every request goes out a second time in
  // a later feedback, at least 10 ms after the first, while the shard is
  // still missing: one lost datagram (or one burst over two back-to-back
  // retransmissions) then costs no keyframe.
  std::vector<std::pair<NackEntry, int64_t>> keep;
  for (const auto& [e, sentUs] : repeatNacks_) {
    if (!reasm_.StillMissing(e)) continue;
    if (nowUs - sentUs >= kRepeatNackUs && f.nacks.size() < kMaxNacks)
      f.nacks.push_back(e);
    else
      keep.emplace_back(e, sentUs);
  }
  repeatNacks_.swap(keep);
  const size_t n = std::min(kMaxNacks - f.nacks.size(), pendingNacks_.size());
  nacksSent_ += f.nacks.size() + n;
  for (size_t i = 0; i < n; ++i) {
    f.nacks.push_back(pendingNacks_[i]);
    repeatNacks_.emplace_back(pendingNacks_[i], nowUs);
  }
  pendingNacks_.erase(pendingNacks_.begin(), pendingNacks_.begin() + static_cast<std::ptrdiff_t>(n));
  const auto body = EncodeMediaFeedback(f);
  return channel_->Seal(PacketType::kMediaFeedback, body.data(), body.size(), out);
}

}  // namespace shs::udp
