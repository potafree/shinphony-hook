// screen_e2e_probe: an engine C client (docs/screen-protocol.md) for
// end-to-end checks of a running screen host on any platform. It connects to
// a host port (the host's own loopback port, or the local end of an SSH -L
// forward) with a token armed beforehand (`shinphony-hook screen arm`),
// sends Hello, Settings, Ping and, at given times, KeyframeRequest, Pause and
// Resume, a pointer move, Clipboard and RegionRequest, and measures what comes
// back: frame rate, capture->arrived latency, bit rate, frame gaps, Pong
// round trips, Region and keyframe delays. The result is one JSON line.
//
// With --udp it also takes the host's UdpOffer (0x90): it probes the offered
// port (PROBE_REQ at 0, 80 and 160 ms, given up after 250 ms), sends
// UdpActivate (0x28) with the PROBE_ACK's path token, reassembles the UDP
// shards (Cauchy RS FEC and NACKs) and sends MEDIA_FEEDBACK every 50 ms and
// TcpMediaFeedback (0x2A) every 250 ms. After 600 ms without a valid
// datagram it sends UdpDeactivate (0x29) and takes the video over SSH again.
// --udp-loss drops that share of arriving datagrams; --udp-drop-at blackholes
// UDP both ways from then on.
#pragma once

#include <cstdint>
#include <iosfwd>
#include <map>
#include <string>
#include <vector>

namespace shs::probe {

using Bytes = std::vector<uint8_t>;

// Monotonic microseconds (std::chrono::steady_clock). The hosts stamp
// VideoFrame with their own monotonic clock: on one machine the Windows host
// (QueryPerformanceCounter) and a POSIX host (CLOCK_MONOTONIC) share it with
// this clock, so capture->arrived is real. When it is not shared (another
// machine, another clock) the probe reports the latency relative to the
// fastest frame instead (clock "unaligned").
int64_t NowMicros();

// Splits the host's byte stream into messages (u8 type, u32 length, payload).
struct HostMessage {
  uint8_t type = 0;
  Bytes payload;
};
class HostReader {
 public:
  // False when a message is larger than the protocol allows; the reader is
  // spent then.
  bool Feed(const uint8_t* data, size_t size, std::vector<HostMessage>* out);

 private:
  Bytes buffer_;
  bool failed_ = false;
};

struct RegionStep {
  double atSeconds = 0;
  uint16_t x = 0, y = 0, width = 0, height = 0;  // width 0: the whole picture again
};

struct Options {
  std::string host = "127.0.0.1";  // IPv4 address
  int port = 0;
  std::string token;
  double seconds = 5;
  int maxWidth = 0, maxHeight = 0;
  // Settings is sent right after Hello when any of these is set.
  int preset = -1;  // 0 Auto, 1 Best, 2 Data saver; -1 not set
  int maxFps = 0;
  uint32_t maxBitsPerSecond = 0;
  int pingMs = 1000;
  double keyframeAt = -1;  // seconds after connecting; < 0: never
  double pauseAt = -1;
  double pauseFor = 2;
  // A pointer move (no buttons) to the picture's centre once a Cursor and a
  // Welcome came, then back to where the cursor was, each checked through
  // the host's Cursor messages.
  double pointerAt = -1;
  double clipboardAt = -1;
  std::string clipboardText;
  std::vector<RegionStep> regions;
  std::string dumpPath;  // Annex B stream of what arrived
  int connectTimeoutMs = 3000;
  // UDP media.
  bool udp = false;
  double udpLossPercent = 0;  // arriving datagrams dropped at random
  double udpDropAt = -1;      // seconds; from then on no datagram in or out
  uint64_t udpSeed = 1;       // for the loss
};

// Milliseconds.
struct Summary {
  int count = 0;
  double p50 = 0, p95 = 0, max = 0;
};

struct RegionResult {
  RegionStep asked;
  double askedMs = -1;    // after connecting
  double regionMs = -1;   // Region came, after the request
  int told[4] = {-1, -1, -1, -1};
  double keyframeMs = -1;  // the first keyframe after Region, after the request
};

struct UdpResult {
  bool offered = false;
  bool active = false;     // activated at least once
  bool activeAtEnd = false;
  int port = 0;
  double upgradeMs = -1;   // UdpOffer -> first frame decoded from UDP
  double probeAckMs = -1;  // first PROBE_REQ -> PROBE_ACK
  int framesUdp = 0, framesTcp = 0, duplicates = 0;
  uint64_t fecRecovered = 0, nacksSent = 0, lostFrames = 0;
  int fallbacks = 0;         // UdpDeactivate sent or received
  int hostDeactivates = 0;   // 0x91 received
  double fallbackMs = -1;    // --udp-drop-at -> first frame over SSH after it
  uint64_t videoBeforeActivate = 0;  // video datagrams that came before UdpActivate went out
  uint64_t datagramsIn = 0, datagramsDropped = 0, forged = 0;
  int seqGaps = 0;           // decoded frame_seq not one more than the last
};

struct Result {
  bool ok = false;
  std::string step;  // when not ok: usage, connect, bye, closed, protocol
  int port = 0;
  double connectMs = -1, acceptedMs = -1, welcomeMs = -1, firstFrameMs = -1;
  int width = 0, height = 0, codec = 0;
  int frames = 0, keyframes = 0;
  uint64_t videoBytes = 0;
  double seconds = 0;  // how long the session ran
  double fps = 0;      // frames arrived per second, first to last frame
  double mbps = 0;     // video bit rate from the first frame to the end
  std::string clock = "none";  // shared, unaligned (relative to the fastest frame), none (no frames)
  Summary captureToArrived;
  Summary frameGaps;
  int gapsOver100Ms = 0, gapsOver500Ms = 0;
  Summary pong;
  int pings = 0;
  // Pause / Resume.
  bool paused = false;
  uint64_t bytesWhilePaused = 0;  // video bytes from 250 ms after Pause to Resume
  double resumeKeyframeMs = -1;   // the first keyframe after Resume
  // Keyframe request.
  double requestedKeyframeMs = -1;
  // Pointer move.
  bool pointerSent = false, pointerDone = false;
  double pointerToCentreMs = -1, pointerBackMs = -1;
  int cursorX = -1, cursorY = -1;
  // Clipboard: sent, and how many host Clipboard messages came (not their text).
  bool clipboardSent = false;
  int hostClipboards = 0;
  std::vector<RegionResult> regions;
  int desktopState = -1, inputBlocked = -1;
  int bye = 0;
  std::string byeDetail;
  double targetMbps = 0;  // the last Stats
  bool haveTiming = false;  // the last Timing
  uint32_t captureToEncodedUs = 0, encodedToSentUs = 0, framesSent = 0, pictures = 0;
  std::map<int, int> types;  // message type -> count
  bool udpAsked = false;
  UdpResult udp;
};

Result Run(const Options& options);

std::string ToJson(const Result& result);

// The command line: parses the arguments, reads the token from --token-file
// or (--token-stdin) the first line of `in`, runs and writes one JSON line to
// `out`. Returns 0 when ok, 1 when the run failed, 2 on a usage error.
int Main(int argc, const char* const* argv, std::istream& in, std::ostream& out, std::ostream& err);

}  // namespace shs::probe
