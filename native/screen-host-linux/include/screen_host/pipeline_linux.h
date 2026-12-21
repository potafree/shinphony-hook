// The Linux video pipeline for a session: a frame source (the portal's
// PipeWire screen cast, or a synthetic pattern) -> VA-API (or OpenH264) on
// its own capture thread, with regions, refine and the session's rate
// admission, as on the Windows host; the pointer's position and shape
// (Cursor, CursorImage), and the desktop's lock state. The session's input
// (input_linux.h) goes to the portal session the pipeline captures from.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "screen_host/encoder.h"
#include "screen_host/cursor_linux.h"
#include "screen_host/frame_source.h"
#include "screen_host/input_linux.h"
#include "screen_host/portal_linux.h"
#include "screen_host/session.h"
#include "screen_host/session_deps.h"

namespace shs {

// Per-stage counters of all pipelines in this process (tools and logs).
struct PipelineCounters {
  std::atomic<int64_t> updates{0};       // Next() returned something
  std::atomic<int64_t> pictures{0};      // ... with a changed picture
  std::atomic<int64_t> heldBack{0};      // the rate said wait (once per held picture)
  std::atomic<int64_t> encoded{0};       // access units out of the encoder
  std::atomic<int64_t> encodeFailed{0};  // pictures the encoder did not take
  std::atomic<int64_t> encodeMicros{0};  // convert + encode, summed
  std::atomic<int64_t> captureToEncodedMicros{0};
};
PipelineCounters& GlobalPipelineCounters();

// Makes a session's frame source; dmabuf: the encoder can take DMA-BUFs.
// nullptr with *error (for Bye permission missing) when there is none.
using SourceFactory = std::function<std::unique_ptr<FrameSource>(bool dmabuf, std::string* error)>;

// The portal's screen cast, opened without a dialog (portal_linux.h);
// result tells the host what the portal said.
SourceFactory PortalSources(std::string stateDir, std::function<void(PortalResult)> result = nullptr);
SourceFactory SyntheticSources(int width, int height, int fps, SyntheticAnimation animation = SyntheticAnimation::kBox);

class LinuxPipeline : public VideoPipeline {
 public:
  // link: where the session's input learns the portal session and the
  // video size (each Start publishes, Stop clears). desktop: polled every
  // 250 ms; DesktopState on change, and nothing is encoded while locked.
  LinuxPipeline(PipelineEvents events, SourceFactory sources, EncoderKind encoder = EncoderKind::kAuto,
                CodecPreference codec = CodecPreference::kAuto, std::shared_ptr<InputLink> link = nullptr,
                std::function<DesktopState()> desktop = nullptr);
  ~LinuxPipeline() override;

  VideoStart Start(int maxWidth, int maxHeight, int64_t bitsPerSecond, int fps) override;
  void Stop() override;
  void RequestKeyframe() override { forceKeyframe_ = true; }
  void SetRate(int64_t bitsPerSecond, int fps) override;
  void Refine() override { refineRequested_ = true; }
  bool SetRegion(const RegionPlan* plan, uint32_t epoch) override;

  std::string encoderName();

 private:
  void Loop();
  bool MakeEncoder();
  bool ApplyRegion();
  void Encode(int64_t captureMicros, bool keyframe);
  void EncodeRefine();
  void Emit(const EncodedPicture& ep, int64_t captureMicros, bool refine);

  PipelineEvents events_;
  SourceFactory sources_;
  EncoderKind encoderKind_;
  CodecPreference codecPref_;
  std::unique_ptr<FrameSource> source_;
  std::unique_ptr<VideoEncoder> encoder_;
  std::mutex nameMu_;
  std::string encoderName_;
  Codec codec_ = Codec::kHevc;
  int srcW_ = 0, srcH_ = 0, videoW_ = 0, videoH_ = 0;

  std::atomic<int> encoderFps_{30}, wantFps_{30};
  std::atomic<int64_t> bitsPerSecond_{0};
  int64_t appliedBps_ = 0;

  std::mutex regionMu_;
  bool regionAsked_ = false, askedWhole_ = true;
  RegionPlan askedPlan_;
  uint32_t askedEpoch_ = 0;
  int encodeW_ = 0, encodeH_ = 0;
  bool cropped_ = false;
  Rect crop_;
  std::atomic<uint32_t> epoch_{0};

  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> forceKeyframe_{true};
  std::atomic<bool> refineRequested_{false};
  bool cursorVisible_ = false;
  int cursorX_ = -1, cursorY_ = -1;
  bool cursorMessages_ = true;  // false when the picture has the pointer drawn in
  CursorImages images_;
  std::shared_ptr<InputLink> link_;
  std::function<DesktopState()> desktop_;
  DesktopState reportedDesktop_ = DesktopState::kActive;
  int64_t lastDesktopCheck_ = 0;
};

// Makes a session's input connector; toClient: the host clipboard's way to
// the client (Clipboard 0x84).
using InputConnectorFactory = std::function<InputConnector(std::function<void(std::string)> toClient)>;

struct LinuxSessionOptions {
  SourceFactory sources;
  EncoderKind encoder = EncoderKind::kAuto;
  CodecPreference codec = CodecPreference::kAuto;
  // The desktop now; polled every 250 ms (DesktopState on change, nothing
  // encoded while locked). Empty: always active.
  std::function<DesktopState()> desktop;
  // Empty: the portal's (libei, else Notify*; the portal clipboard).
  InputConnectorFactory input;
  // InputBlocked changes, for the host's status.
  std::function<void(bool)> inputBlocked;
};

SessionDepsFactory LinuxSessionDeps(LinuxSessionOptions options);
SessionDepsFactory LinuxSessionDeps(SourceFactory sources, EncoderKind encoder = EncoderKind::kAuto,
                                    CodecPreference codec = CodecPreference::kAuto);

}  // namespace shs
