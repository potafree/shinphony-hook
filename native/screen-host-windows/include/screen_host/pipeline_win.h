// The Windows video pipeline for a session: Desktop Duplication of the
// primary display -> D3D11 video processor -> Media Foundation hardware
// encoder, on its own capture thread, plus the SendInput sink that uses the
// same display geometry.
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include "screen_host/capture.h"
#include "screen_host/convert.h"
#include "screen_host/d3d.h"
#include "screen_host/encoder.h"
#include "screen_host/input_win.h"
#include "screen_host/server_win.h"

namespace shs {

// Per-stage counters of all pipelines in this process (for tools and logs).
struct PipelineCounters {
  std::atomic<int64_t> acquired{0};        // AcquireNextFrame returned a frame
  std::atomic<int64_t> pictures{0};        // ... with a changed picture
  std::atomic<int64_t> heldBack{0};        // the rate said wait (counted once per held picture)
  std::atomic<int64_t> encoded{0};         // handed to the encoder
  std::atomic<int64_t> encoderBusy{0};     // the encoder did not take it in time
  std::atomic<int64_t> outputs{0};         // access units out of the encoder
  std::atomic<int64_t> acquireWaitMicros{0};  // time blocked in AcquireNextFrame
  std::atomic<int64_t> convertMicros{0};   // CopyResource + video processor submit
  std::atomic<int64_t> encodeWaitMicros{0};  // waiting for the encoder to take input
  std::atomic<int64_t> encodeMicros{0};    // capture -> encoded (sum over outputs)
  std::atomic<int64_t> inputCalls{0};      // input messages handed to SendInput
};
PipelineCounters& GlobalPipelineCounters();

// This process's session desktop now: the WTS lock state, then whether the
// input desktop is the user's ("Default"). Desktop Duplication alone cannot
// tell: Windows 11 keeps it alive on the lock screen with no new frames.
DesktopState CurrentDesktopState();

class DxgiPipeline : public VideoPipeline {
 public:
  explicit DxgiPipeline(PipelineEvents events, CodecPreference codec = CodecPreference::kAuto);
  ~DxgiPipeline() override;

  VideoStart Start(int maxWidth, int maxHeight, int64_t bitsPerSecond, int fps) override;
  void Stop() override;
  void RequestKeyframe() override { forceKeyframe_ = true; }
  void SetRate(int64_t bitsPerSecond, int fps) override;
  void Refine() override { refineRequested_ = true; }
  bool SetRegion(const RegionPlan* plan, uint32_t epoch) override;

  // For input: the captured display and the video size (thread-safe).
  void Geometry(DisplayGeometry* display, int* videoW, int* videoH);

 private:
  void Loop();
  bool MakeEncoder();  // at encodeW_ x encodeH_, encoderFps_, bitsPerSecond_, for epoch_
  // Capture thread: a region asked for since the last picture (a new
  // converter and encoder); false when it could not be made.
  bool ApplyRegion();
  bool OpenCapture();  // false: not available (secure desktop)
  void Encode(int64_t captureMicros, bool keyframe, bool refine);
  void OnEncoded(const EncodedFrame& f, uint32_t epoch);
  void ReportCursor(const CapturedFrame& frame);

  PipelineEvents events_;
  CodecPreference codecPref_;
  PrimaryDisplay display_;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  DesktopCapture capture_;
  VideoConverter converter_;
  std::unique_ptr<MfEncoder> encoder_;
  Codec codec_ = Codec::kHevc;
  // The encoder's rate control budgets per frame at its frame rate, so it
  // runs at the session's max fps; a new max fps makes a new encoder.
  std::atomic<int> encoderFps_{30};
  std::atomic<int> wantFps_{30};
  std::atomic<int64_t> bitsPerSecond_{0};
  bool mfStarted_ = false;

  std::mutex geoMu_;
  DisplayGeometry geometry_{};
  // videoW_ x videoH_: the full picture (Welcome; input and cursor use it).
  int videoW_ = 0, videoH_ = 0, desktopW_ = 0, desktopH_ = 0;

  // The region: asked for on the session's thread, applied on the capture
  // thread. encodeW_ x encodeH_ is what the encoder takes, crop_ the part
  // of the display (none: the whole picture), epoch_ what frames carry.
  std::mutex regionMu_;
  bool regionAsked_ = false;
  bool askedWhole_ = true;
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
  std::atomic<int64_t> refineCapture_{-1};
  int64_t lastCaptureMicros_ = 0;
  bool active_ = false;
  int64_t lastDesktopCheck_ = 0;
  int64_t lastInputCheck_ = 0;
  bool inputBlocked_ = false;
  DesktopState reported_ = DesktopState::kActive;
};

class WinInputSink : public InputSink {
 public:
  explicit WinInputSink(DxgiPipeline* pipeline) : pipeline_(pipeline) {}
  void Pointer(int x, int y, uint8_t buttons) override;
  void Scroll(int x, int y, int dx, int dy) override;
  void Key(uint32_t keysym, bool down) override {
    ++GlobalPipelineCounters().inputCalls;
    injector_.Key(keysym, down);
  }
  void Text(const std::string& utf8) override {
    ++GlobalPipelineCounters().inputCalls;
    injector_.Text(utf8);
  }
  void Clipboard(const std::string& utf8) override { SetClipboardText(utf8); }
  void ReleaseAll() override { injector_.ReleaseAll(); }

 private:
  void UpdateGeometry();
  DxgiPipeline* pipeline_;
  InputInjector injector_;
};

// The factory ScreenServer needs: a DxgiPipeline and a WinInputSink per session.
ScreenServer::DepsFactory WindowsSessionDeps(CodecPreference codec = CodecPreference::kAuto);

}  // namespace shs
