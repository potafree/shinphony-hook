#include "screen_host/udp_wire.h"

#include <cstring>

#include "udp_bytes.h"

namespace shs::udp {

using bytes::Get16;
using bytes::Get32;
using bytes::Get64;
using bytes::Put16;
using bytes::Put32;
using bytes::Put64;
using bytes::Reader;
using bytes::Writer;

namespace {

bool KnownType(uint8_t t) { return t >= 0x1 && t <= 0x6; }

void PadTo(std::vector<uint8_t>& v, size_t n) {
  if (v.size() < n) v.resize(n, 0);
}

}  // namespace

void EncodeOuterHeader(const OuterHeader& h, uint8_t out[kOuterHeaderSize]) {
  out[0] = kMagic;
  out[1] = static_cast<uint8_t>((kVersion << 4) | (static_cast<uint8_t>(h.type) & 0x0f));
  Put16(out + 2, h.generation);
  Put64(out + 4, h.sessionId);
  Put64(out + 12, h.seq);
}

bool DecodeOuterHeader(const uint8_t* data, size_t len, OuterHeader* h) {
  if (len < kOverhead || len > kMaxDatagram) return false;
  if (data[0] != kMagic || (data[1] >> 4) != kVersion || !KnownType(data[1] & 0x0f)) return false;
  h->type = static_cast<PacketType>(data[1] & 0x0f);
  h->generation = Get16(data + 2);
  h->sessionId = Get64(data + 4);
  h->seq = Get64(data + 12);
  return true;
}

size_t SealDatagram(const uint8_t key[kKeySize], const uint8_t salt[kSaltSize], const OuterHeader& h,
                    const uint8_t* inner, size_t innerLen, uint8_t* out) {
  if (innerLen > kMaxInner) return 0;
  EncodeOuterHeader(h, out);
  const auto nonce = MakeNonce(salt, h.seq);
  AeadSeal(key, nonce.data(), out, kOuterHeaderSize, inner, innerLen, out + kOuterHeaderSize);
  return kOverhead + innerLen;
}

bool OpenDatagram(const uint8_t key[kKeySize], const uint8_t salt[kSaltSize], const uint8_t* data, size_t len,
                  OuterHeader* h, uint8_t* inner, size_t* innerLen) {
  OuterHeader hdr;
  if (!DecodeOuterHeader(data, len, &hdr)) return false;
  const auto nonce = MakeNonce(salt, hdr.seq);
  if (!AeadOpen(key, nonce.data(), data, kOuterHeaderSize, data + kOuterHeaderSize, len - kOuterHeaderSize, inner))
    return false;
  *h = hdr;
  *innerLen = len - kOverhead;
  return true;
}

SecureChannel::SecureChannel(const SessionKeys& keys, uint64_t sessionId, Side side) : sessionId_(sessionId) {
  const bool host = side == Side::kHost;
  std::memcpy(sendKey_, host ? keys.h2c : keys.c2h, kKeySize);
  std::memcpy(sendSalt_, host ? keys.saltH2c : keys.saltC2h, kSaltSize);
  std::memcpy(recvKey_, host ? keys.c2h : keys.h2c, kKeySize);
  std::memcpy(recvSalt_, host ? keys.saltC2h : keys.saltH2c, kSaltSize);
}

SecureChannel::~SecureChannel() { Wipe(); }

void SecureChannel::Wipe() {
  SecureZero(sendKey_, sizeof(sendKey_));
  SecureZero(sendSalt_, sizeof(sendSalt_));
  SecureZero(recvKey_, sizeof(recvKey_));
  SecureZero(recvSalt_, sizeof(recvSalt_));
  wiped_ = true;
}

size_t SecureChannel::Seal(PacketType type, const uint8_t* inner, size_t innerLen, uint8_t* out) {
  if (wiped_ || nextSeq_ > kLastPacketSeq || innerLen > kMaxInner) return 0;
  OuterHeader h;
  h.type = type;
  h.generation = generation_;
  h.sessionId = sessionId_;
  h.seq = nextSeq_;
  const size_t n = SealDatagram(sendKey_, sendSalt_, h, inner, innerLen, out);
  if (n) ++nextSeq_;
  return n;
}

SecureChannel::OpenResult SecureChannel::Open(const uint8_t* data, size_t len, OuterHeader* h, uint8_t* inner,
                                              size_t* innerLen) {
  OuterHeader hdr;
  if (wiped_ || !DecodeOuterHeader(data, len, &hdr)) return OpenResult::kMalformed;
  if (hdr.sessionId != sessionId_) return OpenResult::kWrongSession;
  if (!replay_.Check(hdr.seq)) return OpenResult::kReplayed;
  if (!OpenDatagram(recvKey_, recvSalt_, data, len, &hdr, inner, innerLen)) return OpenResult::kForged;
  replay_.Accept(hdr.seq);
  *h = hdr;
  return OpenResult::kOk;
}

std::vector<uint8_t> EncodeProbeReq(const ProbeReq& p) {
  std::vector<uint8_t> v;
  Writer w(v);
  w.U64(p.probeNonce);
  w.U64(p.clientMonoUs);
  w.U16(p.maxUdpPayload);
  PadTo(v, kProbeInnerSize);
  return v;
}

std::optional<ProbeReq> DecodeProbeReq(const uint8_t* data, size_t len) {
  if (len != kProbeInnerSize) return std::nullopt;
  ProbeReq p;
  p.probeNonce = Get64(data);
  p.clientMonoUs = Get64(data + 8);
  p.maxUdpPayload = Get16(data + 16);
  return p;
}

std::vector<uint8_t> EncodeProbeAck(const ProbeAck& p) {
  std::vector<uint8_t> v;
  Writer w(v);
  w.U64(p.probeNonce);
  w.U64(p.clientMonoUs);
  w.U64(p.hostMonoUs);
  w.U32(p.pathToken);
  PadTo(v, kProbeInnerSize);
  return v;
}

std::optional<ProbeAck> DecodeProbeAck(const uint8_t* data, size_t len) {
  if (len != kProbeInnerSize) return std::nullopt;
  ProbeAck p;
  p.probeNonce = Get64(data);
  p.clientMonoUs = Get64(data + 8);
  p.hostMonoUs = Get64(data + 16);
  p.pathToken = Get32(data + 24);
  return p;
}

void EncodeShardHeader(const VideoShardHeader& h, uint8_t out[kShardHeaderSize]) {
  Put32(out, h.frameSeq);
  Put32(out + 4, h.frameTotalLen);
  Put32(out + 8, h.sendMicros);
  Put16(out + 12, h.captureDelta100us);
  Put16(out + 14, h.formatEpoch);
  Put16(out + 16, h.regionEpoch);
  out[18] = h.flags;
  out[19] = h.totalBlocks;
  out[20] = h.blockIdx;
  out[21] = h.shardIdx;
  out[22] = h.blockK;
  out[23] = h.blockM;
}

std::optional<VideoShardHeader> DecodeShardHeader(const uint8_t* data, size_t len) {
  if (len < kShardHeaderSize) return std::nullopt;
  VideoShardHeader h;
  h.frameSeq = Get32(data);
  h.frameTotalLen = Get32(data + 4);
  h.sendMicros = Get32(data + 8);
  h.captureDelta100us = Get16(data + 12);
  h.formatEpoch = Get16(data + 14);
  h.regionEpoch = Get16(data + 16);
  h.flags = data[18];
  h.totalBlocks = data[19];
  h.blockIdx = data[20];
  h.shardIdx = data[21];
  h.blockK = data[22];
  h.blockM = data[23];
  if (h.totalBlocks == 0 || h.blockIdx >= h.totalBlocks || h.blockK == 0 || h.blockK > 32 || h.blockM > 12 ||
      h.shardIdx >= h.blockK + h.blockM || h.frameTotalLen == 0)
    return std::nullopt;
  return h;
}

void StampSendMicros(uint8_t* shard, uint32_t micros) { Put32(shard + 8, micros); }

std::vector<uint8_t> EncodeInlineMeta(const InlineMeta& m) {
  std::vector<uint8_t> v;
  Writer w(v);
  w.U16(m.regionX);
  w.U16(m.regionY);
  w.U16(m.regionW);
  w.U16(m.regionH);
  w.U8(m.codec);
  const size_t count = m.parameterSets.size() > 255 ? 255 : m.parameterSets.size();
  w.U8(static_cast<uint8_t>(count));
  for (size_t i = 0; i < count; ++i) {
    const auto& ps = m.parameterSets[i];
    const size_t n = ps.size() > 0xffff ? 0xffff : ps.size();
    w.U16(static_cast<uint16_t>(n));
    w.Raw(ps.data(), n);
  }
  return v;
}

std::optional<InlineMeta> DecodeInlineMeta(const uint8_t* data, size_t len, size_t* consumed) {
  Reader r(data, len);
  InlineMeta m;
  m.regionX = r.U16();
  m.regionY = r.U16();
  m.regionW = r.U16();
  m.regionH = r.U16();
  m.codec = r.U8();
  const uint8_t count = r.U8();
  for (uint8_t i = 0; i < count && !r.failed(); ++i) {
    const uint16_t n = r.U16();
    const uint8_t* p = r.Raw(n);
    if (p) m.parameterSets.emplace_back(p, p + n);
  }
  if (r.failed()) return std::nullopt;
  if (consumed) *consumed = r.offset();
  return m;
}

std::vector<uint8_t> BuildFrameEnvelope(const InlineMeta* meta, const uint8_t* sample, size_t sampleLen) {
  std::vector<uint8_t> v;
  if (meta) v = EncodeInlineMeta(*meta);
  if (sampleLen) v.insert(v.end(), sample, sample + sampleLen);
  return v;
}

std::optional<EnvelopeView> SplitFrameEnvelope(uint8_t flags, const uint8_t* envelope, size_t len) {
  EnvelopeView view;
  size_t used = 0;
  if (flags & kFlagInlineMeta) {
    view.meta = DecodeInlineMeta(envelope, len, &used);
    if (!view.meta) return std::nullopt;
  }
  view.sample = envelope + used;
  view.sampleLen = len - used;
  return view;
}

bool EpochNewer(uint16_t a, uint16_t b) {
  const uint16_t d = static_cast<uint16_t>(a - b);
  return d != 0 && d < 0x8000;
}

bool EpochTracker::OfferFormat(uint16_t epoch) {
  if (haveFormat_ && !EpochNewer(epoch, format_)) return false;
  haveFormat_ = true;
  format_ = epoch;
  return true;
}

bool EpochTracker::OfferRegion(uint16_t epoch) {
  if (haveRegion_ && !EpochNewer(epoch, region_)) return false;
  haveRegion_ = true;
  region_ = epoch;
  return true;
}

std::vector<uint8_t> EncodeMediaFeedback(const MediaFeedback& f) {
  std::vector<uint8_t> v;
  Writer w(v);
  w.U32(f.lastDecodedFrameSeq);
  w.U32(f.lastCompleteFrameSeq);
  w.U32(f.receivedKbps);
  w.U32(static_cast<uint32_t>(f.owdUs));
  w.U16(f.lossQ16);
  w.U16(f.sshRttMs);
  w.U32(f.ackSeq);
  w.U8(f.flags);
  const size_t n = f.nacks.size() > kMaxNacks ? kMaxNacks : f.nacks.size();
  w.U8(static_cast<uint8_t>(n));
  for (size_t i = 0; i < n; ++i) {
    w.U32(f.nacks[i].frameSeq);
    w.U8(f.nacks[i].blockIdx);
    w.U8(f.nacks[i].shardIdx);
  }
  return v;
}

std::optional<MediaFeedback> DecodeMediaFeedback(const uint8_t* data, size_t len) {
  Reader r(data, len);
  MediaFeedback f;
  f.lastDecodedFrameSeq = r.U32();
  f.lastCompleteFrameSeq = r.U32();
  f.receivedKbps = r.U32();
  f.owdUs = static_cast<int32_t>(r.U32());
  f.lossQ16 = r.U16();
  f.sshRttMs = r.U16();
  f.ackSeq = r.U32();
  f.flags = r.U8();
  const uint8_t n = r.U8();
  if (r.failed() || n > kMaxNacks) return std::nullopt;
  for (uint8_t i = 0; i < n; ++i) {
    NackEntry e;
    e.frameSeq = r.U32();
    e.blockIdx = r.U8();
    e.shardIdx = r.U8();
    f.nacks.push_back(e);
  }
  if (r.failed() || r.remaining() != 0) return std::nullopt;
  return f;
}

std::vector<uint8_t> EncodeHeartbeat(const Heartbeat& h) {
  std::vector<uint8_t> v;
  Writer w(v);
  w.U64(h.senderMonoUs);
  w.U64(h.echoedPeerMonoUs);
  return v;
}

std::optional<Heartbeat> DecodeHeartbeat(const uint8_t* data, size_t len) {
  if (len != 16) return std::nullopt;
  Heartbeat h;
  h.senderMonoUs = Get64(data);
  h.echoedPeerMonoUs = Get64(data + 8);
  return h;
}

}  // namespace shs::udp
