// Both ends of one UDP media session, without sockets: callers move
// datagrams and pass the time. The host side is what shs_udp.h wraps; the
// client side drives the tests and the probe.
//
// Path validation (anti-amplification): a valid PROBE_REQ gets exactly one
// PROBE_ACK of the same size, carrying a path token bound to the address it
// came from. No video leaves until the client echoes that token (UdpActivate
// over SSH), which proves it receives at that address.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "screen_host/udp_crypto.h"
#include "screen_host/udp_pacer.h"
#include "screen_host/udp_rate.h"
#include "screen_host/udp_sharder.h"
#include "screen_host/udp_wire.h"

namespace shs::udp {

struct Endpoint {
  std::array<uint8_t, 16> ip{};
  uint8_t ipLen = 0;  // 4 or 16
  uint16_t port = 0;
  bool operator==(const Endpoint&) const = default;
};

class HostSession {
 public:
  enum class Event { kDropped, kProbe, kFeedback, kHeartbeat };

  HostSession(const uint8_t masterSecret[kKeySize], uint64_t sessionId, UdpRateConfig rate = {});
  ~HostSession();
  HostSession(const HostSession&) = delete;
  HostSession& operator=(const HostSession&) = delete;

  // One datagram from the network. For a probe, *reply gets the PROBE_ACK to
  // send back to `from`; otherwise reply is left empty.
  Event Receive(const uint8_t* data, size_t len, const Endpoint& from, int64_t nowUs, std::vector<uint8_t>* reply);
  // The client's echo of a PROBE_ACK (UdpActivate). True when it matches the
  // newest probe; video then goes to that probe's address.
  bool Activate(uint64_t probeNonce, uint32_t pathToken);
  // Video went back to SSH: nothing more is sent to the peer until the next
  // Activate (after a fresh probe), queued shards are dropped and the
  // feedback watchdog starts over. The keys stay.
  void Deactivate();
  // Feedback that came another way (over SSH, TcpMediaFeedback); a
  // MEDIA_FEEDBACK datagram goes through Receive.
  void OnFeedback(const MediaFeedback& fb, int64_t nowUs);
  bool pathValidated() const { return validated_; }
  const Endpoint& peer() const { return peer_; }

  // Cuts a frame into shards behind the pacer. False before the path is
  // validated, after Close, or for an empty or oversized envelope.
  bool SubmitFrame(const FrameInfo& frame, const uint8_t* envelope, size_t len, int64_t nowUs);
  // The next paced datagram, sealed and stamped now (at most kMaxDatagram
  // bytes into out); 0 when nothing may leave yet.
  size_t Poll(int64_t nowUs, uint8_t* out);
  // When Poll can next return a datagram; -1 when nothing is queued.
  int64_t NextSendUs(int64_t nowUs);
  // A HEARTBEAT datagram (for when the screen is still); 0 before validation.
  size_t MakeHeartbeat(int64_t nowUs, uint8_t* out);
  // Watchdog and pacing rate; call every few milliseconds.
  void Tick(int64_t nowUs);
  // True once per keyframe the client asked for, at most every
  // max(250 ms, 2 x RTT).
  bool TakeKeyframeRequest(int64_t nowUs);
  // Zeroes the keys and drops everything queued.
  void Close();

  const UdpRateController& rate() const { return rate_; }
  const Pacer& pacer() const { return pacer_; }
  uint64_t retransmitted() const { return retransmitted_; }
  uint64_t dropped() const { return dropped_; }
  int lastRttMs() const { return lastRttMs_; }
  // From the newest MEDIA_FEEDBACK (or TcpMediaFeedback passed to OnFeedback).
  uint32_t lastDecodedFrameSeq() const { return lastDecoded_; }

 private:
  SessionKeys keys_;
  std::unique_ptr<SecureChannel> channel_;
  UdpRateController rate_;
  Pacer pacer_;
  RetransmitRing ring_;
  bool closed_ = false;
  bool validated_ = false;
  Endpoint peer_;
  struct PendingProbe {
    bool valid = false;
    Endpoint from;
    uint64_t nonce = 0;
    uint32_t token = 0;
  } probe_;
  bool keyframeAsked_ = false;
  int64_t lastKeyframeUs_ = INT64_MIN / 2;
  int lastRttMs_ = 0;
  uint64_t retransmitted_ = 0, dropped_ = 0;
  uint64_t lastPeerMonoUs_ = 0;
  uint32_t lastDecoded_ = 0;
};

class ClientSession {
 public:
  enum class Event { kDropped, kProbeAck, kShard, kHeartbeat };

  ClientSession(const uint8_t masterSecret[kKeySize], uint64_t sessionId);
  ~ClientSession();
  ClientSession(const ClientSession&) = delete;
  ClientSession& operator=(const ClientSession&) = delete;

  size_t MakeProbe(uint64_t probeNonce, int64_t nowUs, uint8_t* out);
  Event Receive(const uint8_t* data, size_t len, int64_t nowUs);
  const std::optional<ProbeAck>& probeAck() const { return probeAck_; }
  // Round trip from SSH Ping/Pong; sets the NACK gate and the deadlines.
  void SetRttMs(int ms);
  // Frames ready for the decoder, in an order it can use.
  std::vector<CompletedFrame> TakeDecodable(int64_t nowUs);
  // A frame decoded from the SSH stream (VideoFrame with HAS_FRAME_SEQ): the
  // UDP frames after it are decodable without a keyframe of their own.
  void NoteDecoded(uint32_t frameSeq) { gate_.NoteDecoded(frameSeq); }
  // Whether NACKs are waiting to go out right away.
  bool HasUrgentFeedback(int64_t nowUs);
  // A MEDIA_FEEDBACK datagram with the pending NACKs (and a keyframe request
  // when the gate wants one).
  size_t MakeFeedback(int64_t nowUs, int sshRttMs, uint8_t* out);

  const SequenceGate& gate() const { return gate_; }
  const Reassembler& reassembler() const { return reasm_; }
  uint64_t lostFrames() const { return lostFrames_; }
  uint64_t forged() const { return forged_; }
  // NACK entries carried by the feedback made so far (repeats included).
  uint64_t nacksSent() const { return nacksSent_; }

 private:
  void Collect(int64_t nowUs);
  int64_t ExpireUs() const;

  SessionKeys keys_;
  std::unique_ptr<SecureChannel> channel_;
  std::optional<ProbeAck> probeAck_;
  Reassembler reasm_;
  SequenceGate gate_;
  LossMeter loss_;
  std::vector<NackEntry> pendingNacks_;
  std::vector<std::pair<NackEntry, int64_t>> repeatNacks_;  // sent once, with when
  int rttMs_ = 100;
  bool haveShard_ = false;
  uint32_t lastShardSendMicros_ = 0;
  int64_t lastShardArrivalUs_ = 0;
  std::vector<std::pair<int64_t, size_t>> rxLog_;  // (time, bytes) for the receive rate
  size_t rxLogHead_ = 0;
  uint64_t lostFrames_ = 0, forged_ = 0, nacksSent_ = 0;
  uint32_t lastComplete_ = 0;
};

}  // namespace shs::udp
