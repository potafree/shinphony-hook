#include "screen_host/typist.h"

#include "screen_host/input_map.h"

namespace shs {

Typist::Typist(Ports ports) : ports_(std::move(ports)) {}

void Typist::Type(std::string_view utf8) {
  for (const TextPiece& piece : SplitText(utf8)) {
    if (piece.isReturn) {
      steps_.push_back(Step{true, 0});
      continue;
    }
    // A surrogate pair goes one unit at a time too: a late reader would
    // read both downs as the low surrogate.
    for (char16_t u : piece.units) steps_.push_back(Step{false, u});
  }
  Done();
}

bool Typist::Done() {
  for (;;) {
    switch (phase_) {
      case Phase::kIdle: {
        if (steps_.empty()) return true;
        const Step step = steps_.front();
        steps_.pop_front();
        if (step.isReturn) {
          ports_.returnKey();
          continue;
        }
        unit_ = step.unit;
        ports_.unicode(unit_, true);
        if (!Waiting()) {
          ports_.unicode(unit_, false);
          continue;
        }
        phase_ = Phase::kDown;
        deadline_ = ports_.now() + kReadTimeoutMicros;
        continue;
      }
      case Phase::kDown: {
        const std::optional<bool> down = ports_.packetDown();
        const bool timedOut = down && !*down && ports_.now() >= deadline_;
        if (down && !*down && !timedOut) return false;
        ports_.unicode(unit_, false);
        if (timedOut) {
          ++timeouts_;
          phase_ = Phase::kIdle;
        } else if (!down) {
          phase_ = Phase::kIdle;  // unknown: no waiting for this key
        } else {
          timeouts_ = 0;
          phase_ = Phase::kUp;
          deadline_ = ports_.now() + kReadTimeoutMicros;
        }
        continue;
      }
      case Phase::kUp: {
        const std::optional<bool> down = ports_.packetDown();
        if (down && *down) {
          if (ports_.now() < deadline_) return false;
          ++timeouts_;
        }
        phase_ = Phase::kIdle;
        continue;
      }
    }
  }
}

void Typist::Release() {
  if (phase_ == Phase::kDown) ports_.unicode(unit_, false);
  phase_ = Phase::kIdle;
  steps_.clear();
}

}  // namespace shs
