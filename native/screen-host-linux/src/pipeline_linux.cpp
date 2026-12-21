#include "screen_host/pipeline_linux.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "screen_host/capture_pipewire.h"
#include "screen_host/clock.h"
#include "screen_host/nal.h"
#include "screen_host/video_math.h"

namespace shs {

PipelineCounters& GlobalPipelineCounters() {
  static PipelineCounters c;
  return c;
}

namespace {

// The portal session and its PipeWire stream as one source: stopping it
// ends both (the desktop's screen-sharing indicator goes away).
class PortalSource : public FrameSource {
 public:
  PortalSource(std::shared_ptr<PortalSession> portal, std::unique_ptr<FrameSource> stream)
      : portal_(std::move(portal)), stream_(std::move(stream)) {}
  ~PortalSource() override { Stop(); }
  bool Start(std::string* error) override { return stream_->Start(error); }
  void Stop() override {
    if (stream_) stream_->Stop();
    if (portal_) portal_->Close();
  }
  bool Next(int timeoutMs, FrameInfo* info) override { return stream_->Next(timeoutMs, info); }
  bool Acquire(Picture* p, bool cpu) override { return stream_->Acquire(p, cpu); }
  void Release() override { stream_->Release(); }
  int width() const override { return stream_->width(); }
  int height() const override { return stream_->height(); }
  bool ended() const override { return stream_->ended(); }
  bool cursorEmbedded() const override { return !portal_->cursorMetadata(); }
  std::shared_ptr<PortalSession> portal() const override { return portal_; }

 private:
  std::shared_ptr<PortalSession> portal_;
  std::unique_ptr<FrameSource> stream_;
};

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Hardware encoders want a reasonable picture: a tiny region is encoded
// larger (the client scales it to the region anyway).
Size AtLeast(Size s, int minSide) {
  const int small = std::min(s.width, s.height);
  if (small >= minSide || small <= 0) return s;
  const double f = static_cast<double>(minSide) / small;
  Size out{static_cast<int>(s.width * f + 1) & ~1, static_cast<int>(s.height * f + 1) & ~1};
  return FitSize(out.width, out.height, 3840, 3840);
}

}  // namespace

SourceFactory PortalSources(std::string stateDir, std::function<void(PortalResult)> result) {
  return [stateDir, result](bool dmabuf, std::string* error) -> std::unique_ptr<FrameSource> {
    PortalOptions o;
    o.stateDir = stateDir;
    o.interactive = false;
    PortalResult r = PortalResult::kFailed;
    std::unique_ptr<PortalSession> portal = PortalSession::Open(o, &r, error);
    if (result) result(r);
    if (!portal) return nullptr;
    PipeWireOptions po;
    po.fd = portal->TakePipeWireFd();
    po.nodeId = portal->streams().front().nodeId;
    const char* env = std::getenv("SHS_PIPEWIRE_DMABUF");
    po.dmabuf = dmabuf && !(env && std::strcmp(env, "0") == 0);
    std::shared_ptr<PortalSession> shared(std::move(portal));
    return std::make_unique<PortalSource>(std::move(shared), MakePipeWireSource(po));
  };
}

SourceFactory SyntheticSources(int width, int height, int fps, SyntheticAnimation animation) {
  return [=](bool, std::string*) { return MakeSyntheticSource(width, height, fps, animation); };
}

LinuxPipeline::LinuxPipeline(PipelineEvents events, SourceFactory sources, EncoderKind encoder, CodecPreference codec,
                             std::shared_ptr<InputLink> link, std::function<DesktopState()> desktop)
    : events_(std::move(events)),
      sources_(std::move(sources)),
      encoderKind_(encoder),
      codecPref_(codec),
      link_(std::move(link)),
      desktop_(std::move(desktop)) {}

LinuxPipeline::~LinuxPipeline() { Stop(); }

std::string LinuxPipeline::encoderName() {
  std::lock_guard<std::mutex> lock(nameMu_);
  return encoderName_;
}

VideoStart LinuxPipeline::Start(int maxWidth, int maxHeight, int64_t bitsPerSecond, int fps) {
  Stop();
  VideoStart out;
  const bool dmabuf = encoderKind_ != EncoderKind::kOpenH264 && !RenderNodes().empty();
  std::string error;
  source_ = sources_ ? sources_(dmabuf, &error) : nullptr;
  if (!source_) {
    out.error = error.empty() ? "screen capture did not start" : error;
    return out;
  }
  if (!source_->Start(&error)) {
    source_.reset();
    out.error = error.empty() ? "screen capture did not start" : error;
    return out;
  }
  srcW_ = source_->width();
  srcH_ = source_->height();
  const Size size = FitSize(srcW_, srcH_, maxWidth, maxHeight);
  {
    std::lock_guard<std::mutex> lock(regionMu_);
    regionAsked_ = false;
  }
  encodeW_ = size.width;
  encodeH_ = size.height;
  cropped_ = false;
  crop_ = {0, 0, srcW_, srcH_};
  encoderFps_ = wantFps_ = fps > 0 ? fps : 30;
  bitsPerSecond_ = bitsPerSecond;
  encoder_.reset();
  if (!MakeEncoder()) {
    source_->Stop();
    source_.reset();
    out.error = "no video encoder";
    return out;
  }
  codec_ = encoder_->codec();
  videoW_ = encoder_->width();
  videoH_ = encoder_->height();
  forceKeyframe_ = true;
  refineRequested_ = false;
  cursorX_ = cursorY_ = -1;
  cursorVisible_ = false;
  cursorMessages_ = !source_->cursorEmbedded();
  images_ = CursorImages{};
  reportedDesktop_ = desktop_ ? desktop_() : DesktopState::kActive;
  lastDesktopCheck_ = NowMicros();
  if (link_) link_->Publish(source_->portal(), videoW_, videoH_, srcW_, srcH_);
  stop_ = false;
  thread_ = std::thread([this] { Loop(); });
  out.ok = true;
  out.width = videoW_;
  out.height = videoH_;
  out.displayWidth = srcW_;
  out.displayHeight = srcH_;
  out.codec = codec_;
  out.lowLatency = true;
  return out;
}

void LinuxPipeline::Stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
  encoder_.reset();
  if (source_) {
    source_->Stop();
    source_.reset();
    if (link_) link_->Publish(nullptr, 0, 0, 0, 0);
  }
}

bool LinuxPipeline::MakeEncoder() {
  EncoderConfig c;
  // After the session's first encoder its codec stays (the client was told
  // in Welcome).
  c.codec = encoder_ || videoW_ ? (codec_ == Codec::kHevc ? CodecPreference::kHevc : CodecPreference::kH264) : codecPref_;
  c.sourceWidth = srcW_;
  c.sourceHeight = srcH_;
  c.crop = crop_;
  c.width = encodeW_;
  c.height = encodeH_;
  c.fps = encoderFps_;
  c.bitsPerSecond = static_cast<uint32_t>(std::max<int64_t>(bitsPerSecond_.load(), 100'000));
  std::string log;
  encoder_.reset();
  encoder_ = shs::MakeEncoder(encoderKind_, c, &log);
  if (!encoder_) return false;
  appliedBps_ = c.bitsPerSecond;
  std::lock_guard<std::mutex> lock(nameMu_);
  encoderName_ = encoder_->name();
  return true;
}

bool LinuxPipeline::SetRegion(const RegionPlan* plan, uint32_t epoch) {
  std::lock_guard<std::mutex> lock(regionMu_);
  regionAsked_ = true;
  askedWhole_ = plan == nullptr;
  if (plan) askedPlan_ = *plan;
  askedEpoch_ = epoch;
  return true;
}

bool LinuxPipeline::ApplyRegion() {
  bool whole;
  RegionPlan plan;
  uint32_t epoch;
  {
    std::lock_guard<std::mutex> lock(regionMu_);
    if (!regionAsked_) return true;
    regionAsked_ = false;
    whole = askedWhole_;
    plan = askedPlan_;
    epoch = askedEpoch_;
  }
  Rect crop{std::clamp(plan.source.left, 0, srcW_), std::clamp(plan.source.top, 0, srcH_),
            std::clamp(plan.source.right, 0, srcW_), std::clamp(plan.source.bottom, 0, srcH_)};
  if (!whole && (crop.right - crop.left < 2 || crop.bottom - crop.top < 2)) whole = true;
  const Size out = whole ? Size{videoW_, videoH_} : AtLeast(plan.output, 128);
  encodeW_ = out.width;
  encodeH_ = out.height;
  cropped_ = !whole;
  crop_ = whole ? Rect{0, 0, srcW_, srcH_} : crop;
  epoch_ = epoch;
  forceKeyframe_ = true;  // the new encoder starts with the current picture
  return MakeEncoder();
}

void LinuxPipeline::SetRate(int64_t bitsPerSecond, int fps) {
  bitsPerSecond_ = bitsPerSecond;
  wantFps_ = fps > 0 ? fps : 30;  // the capture thread makes a new encoder when it differs
}

void LinuxPipeline::Emit(const EncodedPicture& ep, int64_t captureMicros, bool refine) {
  PackedAccessUnit packed = PackAccessUnit(codec_, ep.annexB.data(), ep.annexB.size());
  EncodedUnit u;
  u.captureMicros = captureMicros;
  u.encodedMicros = NowMicros();
  u.keyframe = packed.keyframe || ep.keyframe;
  u.refine = refine;
  u.epoch = epoch_.load();
  u.parameterSets = std::move(packed.parameterSets);
  u.sample = std::move(packed.sample);
  PipelineCounters& c = GlobalPipelineCounters();
  ++c.encoded;
  c.captureToEncodedMicros += u.encodedMicros - captureMicros;
  if (events_.frame) events_.frame(std::move(u));
}

void LinuxPipeline::Encode(int64_t captureMicros, bool keyframe) {
  if (appliedBps_ != bitsPerSecond_.load()) {
    appliedBps_ = bitsPerSecond_.load();
    encoder_->SetBitrate(static_cast<uint32_t>(std::max<int64_t>(appliedBps_, 100'000)));
  }
  Picture pic;
  if (!source_->Acquire(&pic, !encoder_->dmabuf())) return;
  EncodedPicture ep;
  const int64_t t0 = NowMicros();
  const bool ok = encoder_->Encode(pic, keyframe, &ep);
  source_->Release();
  GlobalPipelineCounters().encodeMicros += NowMicros() - t0;
  if (!ok) {
    ++GlobalPipelineCounters().encodeFailed;
    if (keyframe) forceKeyframe_ = true;
    return;
  }
  Emit(ep, captureMicros, false);
}

void LinuxPipeline::EncodeRefine() {
  EncodedPicture ep;
  const int64_t t0 = NowMicros();
  if (!encoder_->EncodeRefine(&ep)) return;
  GlobalPipelineCounters().encodeMicros += NowMicros() - t0;
  Emit(ep, t0, true);
}

void LinuxPipeline::Loop() {
  bool pending = false;  // a changed picture not encoded yet (the rate said wait)
  int64_t pendingCapture = 0;
  bool havePicture = false;
  PipelineCounters& counters = GlobalPipelineCounters();
  while (!stop_) {
    if (source_->ended()) {
      // The portal session or the compositor ended the cast: nothing more
      // comes (the client sees no frames; the session's own rules apply).
      SleepMs(100);
      continue;
    }
    if (!ApplyRegion()) {
      encoder_.reset();  // retried with the next region change or restart
    }
    if (wantFps_ != encoderFps_) {
      encoderFps_ = wantFps_.load();
      if (MakeEncoder()) forceKeyframe_ = true;
    }
    if (!encoder_) {
      SleepMs(50);
      continue;
    }
    if (desktop_ && NowMicros() - lastDesktopCheck_ >= 250'000) {
      lastDesktopCheck_ = NowMicros();
      const DesktopState d = desktop_();
      if (d != reportedDesktop_) {
        reportedDesktop_ = d;
        if (events_.desktop) events_.desktop(d);
      }
    }
    if (reportedDesktop_ != DesktopState::kActive) {
      // Locked: the stream keeps flowing, nothing is encoded (the session
      // asks for a keyframe once the desktop is back).
      FrameInfo skip;
      source_->Next(50, &skip);
      pending = false;
      continue;
    }
    if (refineRequested_.exchange(false) && havePicture) {
      EncodeRefine();
      continue;
    }
    FrameInfo f;
    if (source_->Next(pending ? 5 : 50, &f)) {
      ++counters.updates;
      if (cursorMessages_ && f.cursorShapeUpdated && events_.cursorImage) {
        if (auto img = images_.Update(f.cursorShape, f.cursorHotX, f.cursorHotY, srcW_, srcH_, videoW_, videoH_)) {
          events_.cursorImage(img->hotX, img->hotY, img->width, img->height, std::move(img->png));
        }
      }
      if (cursorMessages_ && f.cursorUpdated && events_.cursor && srcW_ > 0 && srcH_ > 0) {
        const int x = std::clamp(static_cast<int>(int64_t{f.cursorX} * videoW_ / srcW_), 0, videoW_);
        const int y = std::clamp(static_cast<int>(int64_t{f.cursorY} * videoH_ / srcH_), 0, videoH_);
        if (x != cursorX_ || y != cursorY_ || f.cursorVisible != cursorVisible_) {
          cursorX_ = x;
          cursorY_ = y;
          cursorVisible_ = f.cursorVisible;
          events_.cursor(x, y, f.cursorVisible);
        }
      }
      if (f.pictureChanged) {
        ++counters.pictures;
        if (pending) ++counters.heldBack;
        // Zoomed in, only changes inside the region count; no damage
        // information: assume everything changed.
        const double share = !f.damageKnown ? 1.0
                             : !cropped_    ? ChangedRowShare(f.damage, srcH_)
                                            : ChangedRowShareIn(f.damage, crop_);
        havePicture = true;
        if (share > 0 || !cropped_) {
          if (events_.picture) events_.picture(share);
          pending = true;
          pendingCapture = f.captureMicros;
        }
      }
    }
    if (pending && (!events_.admit || events_.admit(std::max(pendingCapture, NowMicros())))) {
      pending = false;
      Encode(pendingCapture, forceKeyframe_.exchange(false));
    } else if (!pending && forceKeyframe_ && havePicture && (!events_.admit || events_.admit(NowMicros()))) {
      // A keyframe request with a still screen: the current picture.
      Encode(NowMicros(), forceKeyframe_.exchange(false));
    }
  }
}

SessionDepsFactory LinuxSessionDeps(LinuxSessionOptions o) {
  return [o](const PipelineEvents& events) {
    auto link = std::make_shared<InputLink>();
    auto video = std::make_unique<LinuxPipeline>(events, o.sources, o.encoder, o.codec, link, o.desktop);
    InputConnector connect = o.input ? o.input(events.clipboard) : PortalInputConnector(events.clipboard);
    auto blocked = [toSession = events.inputBlocked, toHost = o.inputBlocked](bool b) {
      if (toSession) toSession(b);
      if (toHost) toHost(b);
    };
    auto input = std::make_unique<LinuxInput>(link, std::move(connect), std::move(blocked));
    return SessionDeps{std::move(video), std::move(input)};
  };
}

SessionDepsFactory LinuxSessionDeps(SourceFactory sources, EncoderKind encoder, CodecPreference codec) {
  LinuxSessionOptions o;
  o.sources = std::move(sources);
  o.encoder = encoder;
  o.codec = codec;
  return LinuxSessionDeps(std::move(o));
}

}  // namespace shs
