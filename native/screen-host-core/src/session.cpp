#include "screen_host/session.h"

#include "screen_host/input_map.h"

#include <algorithm>
#include <type_traits>

namespace shs {

bool InjectionBlocked(bool foregroundTokenReadable, uint32_t foregroundIntegrity, uint32_t ownIntegrity) {
  return !foregroundTokenReadable || foregroundIntegrity > ownIntegrity;
}

DesktopState DesktopFrom(bool sessionLocked, bool inputDesktopIsDefault) {
  if (sessionLocked) return DesktopState::kLocked;
  return inputDesktopIsDefault ? DesktopState::kActive : DesktopState::kSecure;
}

uint32_t Fnv1a(const std::vector<uint8_t>& data) {
  uint32_t h = 0x811C9DC5u;
  for (uint8_t b : data) {
    h ^= b;
    h *= 0x01000193u;
  }
  return h;
}

Session::Session(Ports ports) : ports_(std::move(ports)) {}

void Session::Send(proto::Bytes bytes, int64_t encodedMicros) {
  if (closed_ || !ports_.send) return;
  inFlight_ += static_cast<int64_t>(bytes.size());
  {
    std::lock_guard<std::mutex> lock(sentMu_);
    pendingSends_.emplace_back(encodedMicros, bytes.size());
  }
  ports_.send(std::move(bytes));
}

void Session::OnSent(size_t bytes, int64_t nowMicros) {
  inFlight_ -= static_cast<int64_t>(bytes);
  std::lock_guard<std::mutex> lock(sentMu_);
  // Messages leave in the order they were queued.
  if (pendingSends_.empty()) return;
  const int64_t encoded = pendingSends_.front().first;
  pendingSends_.pop_front();
  if (encoded >= 0) {
    sendDelaySum_ += nowMicros - encoded;
    ++sendDelayCount_;
  }
}

bool Session::Admit(int64_t captureMicros) {
  std::lock_guard<std::mutex> lock(rateMu_);
  const int64_t before = rate_.bitsPerSecond();
  const bool admitted = rate_.Admit(captureMicros, inFlight_.load());
  if (rate_.bitsPerSecond() != before && ports_.video) ports_.video->SetRate(rate_.bitsPerSecond(), fps_);
  return admitted;
}

void Session::Begin(const proto::Hello& hello, DesktopState desktop, int64_t nowMicros,
                    const std::vector<proto::ClientMessage>& early) {
  requestW_ = hello.maxWidth;
  requestH_ = hello.maxHeight;
  // Settings that came with the Hello shape the first capture (no restart).
  for (const auto& m : early) {
    if (std::holds_alternative<proto::Settings>(m)) OnMessage(m, nowMicros);
  }
  BeginVideo(hello, desktop, nowMicros);
  for (const auto& m : early) {
    if (!std::holds_alternative<proto::Settings>(m)) OnMessage(m, nowMicros);
  }
}

void Session::BeginVideo(const proto::Hello&, DesktopState desktop, int64_t nowMicros) {
  desktop_ = desktop;
  if (desktop_ != DesktopState::kActive) notActiveSince_ = nowMicros;
  lastTimingMicros_ = nowMicros;
  lastStatsMicros_ = nowMicros;
  started_ = true;
  if (desktop_ != DesktopState::kActive) {
    // Nothing is captured before the user's desktop is back: DesktopState
    // now, Welcome once it is active.
    Send(proto::DesktopState(desktop_));
    lastDesktopPoll_ = nowMicros;
    return;
  }
  StartVideo(nowMicros);
}

void Session::StartVideo(int64_t now) {
  int64_t bps;
  {
    std::lock_guard<std::mutex> lock(rateMu_);
    bps = rate_.bitsPerSecond();
  }
  video_ = ports_.video->Start(requestW_, requestH_, bps, fps_);
  if (!video_.ok) {
    End(proto::ByeReason::kPermissionMissing, video_.error.empty() ? "screen capture did not start" : video_.error);
    return;
  }
  videoStarted_ = true;
  needFormat_ = true;
  sentParameterSets_.clear();
  Send(proto::Welcome(static_cast<uint16_t>(video_.width), static_cast<uint16_t>(video_.height), video_.codec));
  // A capture restart goes back to the whole picture (the pipeline's Start).
  regionRefine_ = false;
  if (hasRegion_) {
    hasRegion_ = false;
    Send(proto::Region(0, 0, 0, 0));
  }
  SendStatsIfChanged(now, true);
}

void Session::OnMessage(const proto::ClientMessage& message, int64_t now) {
  if (closed_) return;
  const bool active = desktop_ == DesktopState::kActive;
  const bool inputAllowed = active && !paused_;
  std::visit(
      [&](const auto& m) {
        using T = std::decay_t<decltype(m)>;
        if constexpr (std::is_same_v<T, proto::Ping>) {
          Send(proto::Pong(m.clockMicros));
        } else if constexpr (std::is_same_v<T, proto::KeyframeRequest>) {
          if (active && videoStarted_) ports_.video->RequestKeyframe();
        } else if constexpr (std::is_same_v<T, proto::NetworkReport>) {
          rttMillis_ = m.rttMillis;
          std::lock_guard<std::mutex> lock(rateMu_);
          rate_.SetRoundTrip(m.rttMillis);
        } else if constexpr (std::is_same_v<T, proto::Settings>) {
          preset_ = m.preset;
          fps_ = m.maxFps > 0 ? m.maxFps : 30;
          int64_t bps;
          {
            std::lock_guard<std::mutex> lock(rateMu_);
            rate_.Configure(m.maxBitsPerSecond, m.maxFps);
            bps = rate_.bitsPerSecond();
          }
          if (videoStarted_) ports_.video->SetRate(bps, fps_);
          if (m.maxWidth != requestW_ || m.maxHeight != requestH_) {
            requestW_ = m.maxWidth;
            requestH_ = m.maxHeight;
            if (!paused_ && videoStarted_ && active) {
              ports_.video->Stop();
              StartVideo(now);
            }
          }
        } else if constexpr (std::is_same_v<T, proto::Pause>) {
          if (!paused_) {
            paused_ = true;
            DropInput();
            if (videoStarted_) ports_.video->Stop();
            pictureSinceRefine_ = false;
          }
        } else if constexpr (std::is_same_v<T, proto::Resume>) {
          if (paused_) {
            paused_ = false;
            lastTimingMicros_ = now;
            if (active) StartVideo(now);
          }
        } else if constexpr (std::is_same_v<T, proto::Pointer>) {
          if (inputAllowed) QueueInput(m, now);
        } else if constexpr (std::is_same_v<T, proto::Scroll>) {
          if (inputAllowed) QueueInput(m, now);
        } else if constexpr (std::is_same_v<T, proto::Key>) {
          if (inputAllowed) QueueInput(m, now);
        } else if constexpr (std::is_same_v<T, proto::Text>) {
          if (inputAllowed) QueueInput(m, now);
        } else if constexpr (std::is_same_v<T, proto::Clipboard>) {
          if (active) ports_.input->Clipboard(m.text);
        } else if constexpr (std::is_same_v<T, proto::RegionRequest>) {
          if (active && !paused_ && videoStarted_) SetRegion(m, now);
        } else {
          // Hello again and CaretWatch: not supported by this host yet; the
          // client keeps its own caret.
        }
      },
      message);
}

void Session::SetRegion(const proto::RegionRequest& m, int64_t now) {
  if (m.width == 0) {
    if (!hasRegion_ || !ports_.video->SetRegion(nullptr, epoch_ + 1)) return;
    hasRegion_ = false;
    Send(proto::Region(0, 0, 0, 0));
  } else {
    const RegionPlan plan = PlanRegion(m.x, m.y, m.width, m.height, video_.width, video_.height,
                                       video_.displayWidth, video_.displayHeight, requestW_, requestH_);
    if (hasRegion_ && plan == region_) return;
    if (!ports_.video->SetRegion(&plan, epoch_ + 1)) return;
    hasRegion_ = true;
    region_ = plan;
    Send(proto::Region(static_cast<uint16_t>(plan.x), static_cast<uint16_t>(plan.y),
                       static_cast<uint16_t>(plan.width), static_cast<uint16_t>(plan.height)));
  }
  // Frames of the old encoder are dropped; the new one starts with its
  // parameter sets and a keyframe of the current picture, which gets one
  // refine once it stays still.
  ++epoch_;
  needFormat_ = true;
  regionRefine_ = true;
  pictureSinceRefine_ = true;
  lastPictureMicros_ = now;
}

void Session::QueueInput(proto::ClientMessage m, int64_t now) {
  if (const auto* text = std::get_if<proto::Text>(&m)) {
    for (std::string& c : TextCharacters(text->text)) {
      if (pendingText_ >= kMaxPendingText) break;
      pendingInput_.push_back(proto::Text{std::move(c)});
      ++pendingText_;
    }
  } else {
    pendingInput_.push_back(std::move(m));
  }
  PumpInput(now);
}

void Session::PumpInput(int64_t now) {
  while (!closed_ && !pendingInput_.empty()) {
    const proto::ClientMessage& m = pendingInput_.front();
    if (const auto* text = std::get_if<proto::Text>(&m)) {
      if (now - lastTextMicros_ < kTextGapMicros) return;
      lastTextMicros_ = now;
      --pendingText_;
      ports_.input->Text(text->text);
    } else if (const auto* ptr = std::get_if<proto::Pointer>(&m)) {
      ports_.input->Pointer(ptr->x, ptr->y, ptr->buttons);
    } else if (const auto* sc = std::get_if<proto::Scroll>(&m)) {
      ports_.input->Scroll(sc->x, sc->y, sc->dx, sc->dy);
    } else if (const auto* k = std::get_if<proto::Key>(&m)) {
      ports_.input->Key(k->keysym, k->down);
    }
    pendingInput_.pop_front();
  }
}

int64_t Session::InputDueMicros() const {
  if (pendingInput_.empty()) return -1;
  return std::holds_alternative<proto::Text>(pendingInput_.front()) ? lastTextMicros_ + kTextGapMicros : 0;
}

void Session::DropInput() {
  pendingInput_.clear();
  pendingText_ = 0;
}

void Session::OnFrame(const EncodedUnit& unit, int64_t now) {
  (void)now;
  if (closed_ || paused_ || desktop_ != DesktopState::kActive) return;
  if (unit.epoch != epoch_) return;  // the encoder before the last region change
  if (!unit.parameterSets.empty() && (needFormat_ || unit.parameterSets != sentParameterSets_)) {
    Send(proto::VideoFormat(video_.codec, unit.parameterSets));
    sentParameterSets_ = unit.parameterSets;
    needFormat_ = false;
  }
  if (needFormat_) return;  // a decoder cannot start without parameter sets
  proto::Bytes frame = proto::VideoFrame(static_cast<uint64_t>(unit.captureMicros), unit.keyframe,
                                         unit.sample.data(), unit.sample.size());
  ++framesSent_;
  if (unit.refine) ++refinesSent_;
  videoBytes_ += unit.sample.size();
  encodeSum_ += unit.encodedMicros - unit.captureMicros;
  ++encodeCount_;
  Send(std::move(frame), unit.encodedMicros);
}

void Session::OnPicture(double changedShare, int64_t now) {
  if (closed_ || paused_) return;
  ++pictures_;
  lastPictureMicros_ = now;
  pictureSinceRefine_ = true;
  changedShare_ += changedShare;
}

void Session::MaybeRefine(int64_t now) {
  if (!pictureSinceRefine_ || paused_ || desktop_ != DesktopState::kActive) return;
  if (now - lastPictureMicros_ < kRefineDelayMicros) return;
  if (!regionRefine_) {
    if (preset_ == 2 || changedShare_ < kRefineMinChangedShare) {
      pictureSinceRefine_ = false;  // this still picture gets no refine; changes keep adding up
      return;
    }
    if (lastRefineMicros_ >= 0 && now - lastRefineMicros_ < kRefineIntervalMicros) return;
  }
  int64_t budget;
  {
    std::lock_guard<std::mutex> lock(rateMu_);
    budget = rate_.budgetBytes();
  }
  if (inFlight_.load() > budget) return;  // try again on a later tick
  lastRefineMicros_ = now;
  pictureSinceRefine_ = false;
  regionRefine_ = false;
  changedShare_ = 0;
  ports_.video->Refine();
}

void Session::OnCursor(int x, int y, bool visible) {
  if (closed_ || paused_) return;
  if (cursorSent_ && x == cursorX_ && y == cursorY_ && visible == cursorVisible_) return;
  cursorSent_ = true;
  cursorX_ = x;
  cursorY_ = y;
  cursorVisible_ = visible;
  Send(proto::Cursor(static_cast<uint16_t>(std::clamp(x, 0, 65535)), static_cast<uint16_t>(std::clamp(y, 0, 65535)),
                     visible));
}

void Session::OnCursorImage(int hotX, int hotY, int width, int height, const std::vector<uint8_t>& png) {
  if (closed_ || paused_) return;
  const uint32_t id = Fnv1a(png);
  if (cursorIds_.count(id)) {
    Send(proto::CursorShape(id));
    return;
  }
  cursorIds_.insert(id);
  Send(proto::CursorImage(id, static_cast<uint16_t>(hotX), static_cast<uint16_t>(hotY),
                          static_cast<uint16_t>(width), static_cast<uint16_t>(height), png));
}

void Session::OnDesktop(DesktopState state, int64_t now) {
  if (closed_ || state == desktop_) return;
  const DesktopState before = desktop_;
  desktop_ = state;
  if (ports_.desktopChanged) ports_.desktopChanged(state);
  if (state != DesktopState::kActive) {
    if (before == DesktopState::kActive) {
      notActiveSince_ = now;
      DropInput();
      ports_.input->ReleaseAll();
    }
    Send(proto::DesktopState(state));
    return;
  }
  Send(proto::DesktopState(state));
  if (paused_) return;
  if (videoStarted_) {
    ports_.video->RequestKeyframe();
  } else {
    StartVideo(now);  // locked at Hello: the first capture starts now
  }
}

void Session::OnInputBlocked(bool blocked) {
  if (closed_ || desktop_ != DesktopState::kActive || blocked == inputBlocked_) return;
  inputBlocked_ = blocked;
  Send(proto::InputBlocked(blocked));
}

void Session::OnHostClipboard(const std::string& utf8) {
  if (closed_ || desktop_ != DesktopState::kActive) return;
  if (utf8.empty() || utf8.size() > kMaxHostClipboardBytes) return;
  if (!proto::ValidUtf8(reinterpret_cast<const uint8_t*>(utf8.data()), utf8.size())) return;
  Send(proto::HostClipboard(utf8));
}

void Session::SendStatsIfChanged(int64_t now, bool force) {
  proto::StatsInfo s;
  {
    std::lock_guard<std::mutex> lock(rateMu_);
    s.targetBitsPerSecond = static_cast<uint32_t>(rate_.bitsPerSecond());
  }
  s.width = static_cast<uint16_t>(video_.width);
  s.height = static_cast<uint16_t>(video_.height);
  s.refineMaxQP = 24;
  s.frames = framesSent_;
  s.refines = refinesSent_;
  s.bytes = videoBytes_;
  if (!force && statsSent_ && s == lastStats_) return;
  lastStats_ = s;
  statsSent_ = true;
  lastStatsMicros_ = now;
  Send(proto::Stats(s));
}

void Session::Tick(int64_t now) {
  if (closed_ || !started_) return;
  if (desktop_ != DesktopState::kActive && now - notActiveSince_ > kLockedTimeoutMicros) {
    End(proto::ByeReason::kHostStopped, "locked");
    return;
  }
  if (!videoStarted_ && desktop_ != DesktopState::kActive && ports_.desktopNow &&
      now - lastDesktopPoll_ >= kDesktopPollMicros) {
    lastDesktopPoll_ = now;
    OnDesktop(ports_.desktopNow(), now);
    if (closed_) return;
  }
  if (paused_) return;
  PumpInput(now);
  MaybeRefine(now);
  if (now - lastStatsMicros_ >= kStatsIntervalMicros) SendStatsIfChanged(now, false);
  const bool framesWentOut = framesSent_ != framesAtLastTiming_;
  const int64_t since = now - lastTimingMicros_;
  if ((framesWentOut && since >= kStatsIntervalMicros) || since >= kHeartbeatMicros) {
    proto::TimingInfo t;
    t.captureToEncodedMicros = encodeCount_ ? static_cast<uint32_t>(encodeSum_ / encodeCount_) : 0;
    const int64_t n = sendDelayCount_.exchange(0);
    const int64_t sum = sendDelaySum_.exchange(0);
    t.encodedToSentMicros = n ? static_cast<uint32_t>(sum / n) : 0;
    t.rttMillis = static_cast<uint16_t>(rttMillis_);
    t.lowLatency = video_.lowLatency;
    t.framesSent = framesSent_;
    t.pictures = pictures_;
    encodeSum_ = encodeCount_ = 0;
    framesAtLastTiming_ = framesSent_;
    lastTimingMicros_ = now;
    Send(proto::Timing(t));
  }
}

void Session::End(proto::ByeReason reason, const std::string& detail) {
  if (closed_) return;
  Send(proto::Bye(reason, detail));
  Close();
}

void Session::Close() {
  if (closed_) return;
  closed_ = true;
  DropInput();
  if (ports_.input) ports_.input->ReleaseAll();
  if (ports_.video && videoStarted_ && video_.ok) ports_.video->Stop();
  if (ports_.close) ports_.close();
}

}  // namespace shs
