// One authenticated engine C session (docs/screen-protocol.md), independent of
// the platform: it reacts to client messages, video and desktop events, and a
// periodic tick, and writes host messages through a transport. Every method
// runs on the session's own thread (the owner serializes them), except
// Admit() and OnSent(), which the pipeline and the transport call from theirs.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "screen_host/nal.h"
#include "screen_host/protocol.h"
#include "screen_host/rate.h"
#include "screen_host/udp_session.h"
#include "screen_host/udp_socket.h"
#include "screen_host/video_math.h"

namespace shs {

struct VideoStart {
  bool ok = false;
  int width = 0, height = 0;  // the video size
  // The captured display in its own pixels (0 = the video size): a region is
  // cropped from it at this density.
  int displayWidth = 0, displayHeight = 0;
  Codec codec = Codec::kHevc;
  bool lowLatency = false;
  std::string error;          // when !ok, for Bye(permission missing)
};

// Capture + encode. Pictures go through admit (rate) before they are encoded;
// encoded access units and cursor/desktop changes come back as events.
class VideoPipeline {
 public:
  virtual ~VideoPipeline() = default;
  // Starts capture for a picture fitted in maxWidth x maxHeight (0 = native);
  // the first frame is a keyframe.
  virtual VideoStart Start(int maxWidth, int maxHeight, int64_t bitsPerSecond, int fps) = 0;
  virtual void Stop() = 0;
  virtual void RequestKeyframe() = 0;
  virtual void SetRate(int64_t bitsPerSecond, int fps) = 0;
  // Encodes the newest picture once more as a sharp keyframe (refine).
  virtual void Refine() = 0;
  // From the next picture on encodes only plan->source at plan->output (a new
  // encoder; its first frame is a keyframe of the current picture), or the
  // whole picture again (nullptr). Frames of the new encoder carry epoch;
  // frames of the old one may still arrive with the previous epoch. false:
  // regions are not supported (the session ignores RegionRequest). Start()
  // goes back to the whole picture and keeps the epoch.
  virtual bool SetRegion(const RegionPlan* plan, uint32_t epoch) {
    (void)plan;
    (void)epoch;
    return false;
  }
};

class InputSink {
 public:
  virtual ~InputSink() = default;
  virtual void Pointer(int x, int y, uint8_t buttons) = 0;
  virtual void Scroll(int x, int y, int dx, int dy) = 0;
  virtual void Key(uint32_t keysym, bool down) = 0;
  virtual void Text(const std::string& utf8) = 0;
  virtual void Clipboard(const std::string& utf8) = 0;
  virtual void ReleaseAll() = 0;
};

struct EncodedUnit {
  int64_t captureMicros = 0;
  int64_t encodedMicros = 0;
  bool keyframe = false;
  bool refine = false;
  uint32_t epoch = 0;  // the region it was encoded for (VideoPipeline::SetRegion)
  std::vector<std::vector<uint8_t>> parameterSets;  // when the unit carries them
  std::vector<uint8_t> sample;                      // length-prefixed NAL units
};

using DesktopState = proto::DesktopStateValue;

// Whether input injected by this process is dropped (UIPI): the foreground
// window's process runs at a higher integrity level, or its token cannot be
// read (an elevated process from a normal one).
bool InjectionBlocked(bool foregroundTokenReadable, uint32_t foregroundIntegrity, uint32_t ownIntegrity);

// locked when the session is locked, secure when another desktop (UAC) has
// the input, else active.
DesktopState DesktopFrom(bool sessionLocked, bool inputDesktopIsDefault);

class Session {
 public:
  struct Ports {
    // Writes a message; the transport calls OnSent(bytes) once it left.
    std::function<void(proto::Bytes)> send;
    std::function<void()> close;
    VideoPipeline* video = nullptr;
    InputSink* input = nullptr;
    // The session's desktop changed (for the host's status file).
    std::function<void(DesktopState)> desktopChanged;
    // The desktop now; polled while the session waits for an active desktop
    // before its first capture.
    std::function<DesktopState()> desktopNow;
    // Opens the session's UDP media socket (docs/screen-protocol.md › UDP
    // media); null, or returning null: video stays on the SSH stream and no
    // UdpOffer is sent. Datagrams that arrive go to OnDatagram.
    std::function<std::unique_ptr<udp::UdpLink>()> openUdp;
    // Random bytes for the UDP keys and session id; null: udp::SecureRandom.
    std::function<bool(uint8_t*, size_t)> random;
  };

  // What the session's UDP media path did (tests, the probe's host).
  struct UdpCounters {
    bool offered = false;     // a UdpOffer is live (socket bound, keys made)
    bool active = false;      // video goes over UDP now
    bool frameSeq = false;    // VideoFrame carries HAS_FRAME_SEQ
    uint64_t sessionId = 0;
    uint32_t lastFrameSeq = 0;  // the newest frame_seq handed out
    uint64_t offers = 0, activations = 0, fallbacks = 0, refusedActivations = 0;
    uint64_t framesUdp = 0, framesTcp = 0, recoveryKeyframes = 0;
    uint64_t activationKeyframes = 0;  // the client could not place the first UDP frame
    uint64_t datagramsIn = 0, probeAcks = 0, videoDatagramsOut = 0, heartbeats = 0;
    int64_t encoderTargetBps = 0;  // last rate the encoder was told while on UDP
  };

  static constexpr int64_t kRefineDelayMicros = 300'000;
  static constexpr int64_t kRefineIntervalMicros = 2'000'000;
  static constexpr double kRefineMinChangedShare = 0.02;
  static constexpr int64_t kStatsIntervalMicros = 1'000'000;
  static constexpr int64_t kHeartbeatMicros = 2'000'000;
  static constexpr int64_t kLockedTimeoutMicros = 600'000'000;
  static constexpr int64_t kDesktopPollMicros = 250'000;
  // Text is typed one character per SendInput, this far apart: an app that
  // falls behind a burst of VK_PACKET events reads later characters as the
  // last one. Input after the text waits behind it, in order. At most
  // kMaxPendingText characters wait; the rest of a longer Text is dropped.
  static constexpr int64_t kTextGapMicros = 8'000;
  static constexpr size_t kMaxPendingText = 4096;
  // A HEARTBEAT goes over UDP when nothing else went out for this long, so
  // the client tells a still screen from a dead path (its 600 ms rule).
  static constexpr int64_t kUdpHeartbeatMicros = 200'000;
  // TcpMediaFeedback older than this no longer holds pictures back (a client
  // that stopped sending it must not stall the video).
  static constexpr int64_t kTcpFeedbackFreshMicros = 1'000'000;

  explicit Session(Ports ports);

  // After the server accepted the Hello (and sent Accepted). early: messages
  // that came with the Hello; their Settings apply before the first capture.
  void Begin(const proto::Hello& hello, DesktopState desktop, int64_t nowMicros,
             const std::vector<proto::ClientMessage>& early = {});
  void OnMessage(const proto::ClientMessage& message, int64_t nowMicros);
  void OnFrame(const EncodedUnit& unit, int64_t nowMicros);
  // A changed picture was captured; changedShare = changed rows / all rows.
  void OnPicture(double changedShare, int64_t nowMicros);
  void OnCursor(int x, int y, bool visible);
  void OnCursorImage(int hotX, int hotY, int width, int height, const std::vector<uint8_t>& png);
  void OnDesktop(DesktopState state, int64_t nowMicros);
  // The pipeline's check of the foreground window: InputBlocked on change.
  void OnInputBlocked(bool blocked);
  // The host's clipboard changed (another app copied text): Clipboard 0x84.
  // Not while the desktop is not active; empty, malformed or larger text
  // than kMaxHostClipboardBytes is not sent.
  static constexpr size_t kMaxHostClipboardBytes = size_t{1} << 20;
  void OnHostClipboard(const std::string& utf8);
  void Tick(int64_t nowMicros);
  // Hands waiting input to the sink once its time has come.
  void PumpInput(int64_t nowMicros);
  // When the next waiting input is due, or -1 when nothing waits.
  int64_t InputDueMicros() const;
  // A datagram on the session's UDP socket (from the link's thread, posted
  // to the session's). Only a valid PROBE_REQ is answered, with exactly one
  // PROBE_ACK of the same size to its sender; no video leaves before the
  // client echoes that probe's path token in UdpActivate.
  void OnDatagram(const uint8_t* data, size_t size, const udp::Endpoint& from, int64_t nowMicros);
  // Sends the paced datagrams that are due (and a heartbeat when idle).
  void PumpUdp(int64_t nowMicros);
  // When PumpUdp has something to send next, or -1 (UDP not active).
  int64_t UdpDueMicros(int64_t nowMicros);
  UdpCounters udpCounters() const;
  void Close();

  // Pipeline thread: whether a picture captured now should be encoded.
  bool Admit(int64_t captureMicros);
  // Transport thread: one queued message (of this many bytes) left, in order.
  void OnSent(size_t bytes, int64_t nowMicros);

  bool closed() const { return closed_; }
  bool paused() const { return paused_; }
  DesktopState desktop() const { return desktop_; }

 private:
  void BeginVideo(const proto::Hello& hello, DesktopState desktop, int64_t nowMicros);
  void StartVideo(int64_t now);
  // encodedMicros: for a video frame, when it was encoded (encoded->sent).
  void Send(proto::Bytes bytes, int64_t encodedMicros = -1);
  void SendStatsIfChanged(int64_t now, bool force);
  void MaybeRefine(int64_t now);
  void SetRegion(const proto::RegionRequest& request, int64_t now);
  void End(proto::ByeReason reason, const std::string& detail);
  // UDP media.
  void OfferUdp();
  void CloseUdp();
  void ActivateUdp(const proto::UdpActivate& m, int64_t now);
  // Video back to SSH; a keyframe when the client may have missed frames.
  void FallBackToTcp(uint32_t lastDecoded, proto::UdpReason reason, bool tellClient, int64_t now);
  void TickUdp(int64_t now);
  void ApplyUdpRate();
  bool SendFrameOverUdp(const EncodedUnit& unit, uint32_t seq, int64_t now);

  Ports ports_;
  std::mutex rateMu_;
  RateController rate_;
  std::atomic<int64_t> inFlight_{0};

  bool started_ = false, closed_ = false, paused_ = false;
  bool videoStarted_ = false;  // capture ran at least once (Welcome sent)
  int64_t lastDesktopPoll_ = 0;
  int requestW_ = 0, requestH_ = 0;
  int fps_ = 30;
  uint8_t preset_ = 0;
  VideoStart video_;
  DesktopState desktop_ = DesktopState::kActive;
  int64_t notActiveSince_ = 0;

  std::vector<std::vector<uint8_t>> sentParameterSets_;
  bool needFormat_ = true;
  // VideoFormat and Region messages sent so far: the n-th is epoch n, which
  // UDP shards carry (and inline on keyframes when it moved on).
  uint16_t formatEpoch_ = 0, regionEpoch_ = 0;

  // UDP media (docs/screen-protocol.md › UDP media).
  std::unique_ptr<udp::UdpLink> udpLink_;
  std::unique_ptr<udp::HostSession> udpHost_;
  std::atomic<bool> udpActive_{false};
  bool clientKnowsUdp_ = false;  // sent 0x28/0x29/0x2A: VideoFrame gets HAS_FRAME_SEQ
  uint32_t frameSeq_ = 0;
  uint32_t lastTaggedTcpSeq_ = 0;  // the newest SSH frame sent with HAS_FRAME_SEQ
  uint16_t inlineFormatEpoch_ = 0, inlineRegionEpoch_ = 0;
  int64_t lastUdpSendMicros_ = 0;
  int64_t appliedUdpBps_ = 0;
  int64_t clientMaxBps_ = 0;   // Settings max bit rate (0: none)
  uint32_t tcpLastDecoded_ = 0;  // from TcpMediaFeedback
  // SSH-side in-flight from TcpMediaFeedback: sample bytes sent minus acked.
  std::atomic<uint64_t> tcpVideoBytesSent_{0}, tcpAckedBytes_{0};
  std::atomic<int64_t> tcpFeedbackMicros_{-1};
  UdpCounters udp_;

  // Refine bookkeeping.
  int64_t lastPictureMicros_ = 0;
  bool pictureSinceRefine_ = false;
  double changedShare_ = 0;
  int64_t lastRefineMicros_ = -1;
  // The first still picture after a region change is refined without the
  // 2 s interval and the 2 % rule, also in Data saver (once per change).
  bool regionRefine_ = false;

  // The zoomed region (none: the whole picture) and the epoch of the frames
  // that show what the client was last told.
  bool hasRegion_ = false;
  RegionPlan region_;
  uint32_t epoch_ = 0;

  // Stats and timing.
  uint32_t framesSent_ = 0, refinesSent_ = 0, pictures_ = 0;
  uint64_t videoBytes_ = 0;
  proto::StatsInfo lastStats_{};
  bool statsSent_ = false;
  int64_t lastStatsMicros_ = 0, lastTimingMicros_ = 0;
  uint32_t framesAtLastTiming_ = 0;
  int64_t encodeSum_ = 0, encodeCount_ = 0;
  std::atomic<int64_t> sendDelaySum_{0}, sendDelayCount_{0};
  std::mutex sentMu_;
  std::deque<std::pair<int64_t, size_t>> pendingSends_;  // per queued message: encoded time (-1), bytes
  int rttMillis_ = 0;

  bool inputBlocked_ = false;

  // Input waiting behind typed text: Pointer, Scroll, Key, and Text of one
  // character each.
  void QueueInput(proto::ClientMessage m, int64_t now);
  void DropInput();
  void SendVideoFormatIfNeeded(const EncodedUnit& unit);
  std::deque<proto::ClientMessage> pendingInput_;
  size_t pendingText_ = 0;
  int64_t lastTextMicros_ = INT64_MIN / 2;

  // Cursor.
  int cursorX_ = -1, cursorY_ = -1;
  bool cursorVisible_ = false, cursorSent_ = false;
  std::set<uint32_t> cursorIds_;
};

// FNV-1a (32 bit), the CursorImage id.
uint32_t Fnv1a(const std::vector<uint8_t>& data);

}  // namespace shs
