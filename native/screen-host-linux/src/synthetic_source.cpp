#include <algorithm>
#include <chrono>
#include <thread>

#include "screen_host/clock.h"
#include "screen_host/frame_source.h"

namespace shs {

void FillBgrx(std::vector<uint8_t>* pixels, int width, int height, uint8_t r, uint8_t g, uint8_t b) {
  pixels->resize(static_cast<size_t>(width) * height * 4);
  for (size_t i = 0; i < pixels->size(); i += 4) {
    (*pixels)[i] = b;
    (*pixels)[i + 1] = g;
    (*pixels)[i + 2] = r;
    (*pixels)[i + 3] = 255;
  }
}

namespace {

class SyntheticSource : public FrameSource {
 public:
  SyntheticSource(int w, int h, int fps, SyntheticAnimation a)
      : w_(w & ~1), h_(h & ~1), fps_(std::max(1, fps)), animation_(a) {}

  bool Start(std::string* error) override {
    if (w_ < 16 || h_ < 16) {
      if (error) *error = "synthetic picture too small";
      return false;
    }
    background_.resize(static_cast<size_t>(w_) * h_ * 4);
    // A soft gradient with rows of "text": 1-pixel marks every few pixels.
    for (int y = 0; y < h_; ++y) {
      for (int x = 0; x < w_; ++x) {
        uint8_t* p = &background_[(static_cast<size_t>(y) * w_ + x) * 4];
        const bool mark = (y % 24) >= 6 && (y % 24) < 16 && ((x * 7 + y / 24 * 13) % 11) < 3 && (x % 160) < 120;
        p[0] = mark ? 30 : static_cast<uint8_t>(200 + x * 40 / w_);
        p[1] = mark ? 30 : static_cast<uint8_t>(210 + y * 30 / h_);
        p[2] = mark ? 40 : 230;
        p[3] = 255;
      }
    }
    pixels_ = background_;
    start_ = NowMicros();
    next_ = start_;
    return true;
  }

  void Stop() override {}

  bool Next(int timeoutMs, FrameInfo* info) override {
    const int64_t now = NowMicros();
    if (next_ > now) {
      const int64_t wait = std::min<int64_t>(next_ - now, int64_t{timeoutMs} * 1000);
      std::this_thread::sleep_for(std::chrono::microseconds(wait));
      if (NowMicros() < next_) return false;
    }
    // Keeps the rate without catching up a backlog.
    next_ = std::max(next_ + 1'000'000 / fps_, NowMicros());
    *info = FrameInfo{};
    info->captureMicros = NowMicros();
    if (animation_ == SyntheticAnimation::kNone && frame_ > 0) {
      ++frame_;
      return false;
    }
    Draw(info);
    info->pictureChanged = true;
    ++frame_;
    return true;
  }

  bool Acquire(Picture* p, bool) override {
    p->width = w_;
    p->height = h_;
    p->format = PixelFormat::kBGRx;
    p->stride = w_ * 4;
    p->data = pixels_.data();
    return true;
  }
  void Release() override {}
  int width() const override { return w_; }
  int height() const override { return h_; }

 private:
  void Draw(FrameInfo* info) {
    if (animation_ == SyntheticAnimation::kFull) {
      // Every row changes: the background scrolls by 2 rows per frame.
      const int shift = static_cast<int>((frame_ * 2) % h_);
      const size_t row = static_cast<size_t>(w_) * 4;
      for (int y = 0; y < h_; ++y) {
        std::copy_n(&background_[static_cast<size_t>((y + shift) % h_) * row], row, &pixels_[static_cast<size_t>(y) * row]);
      }
      DrawBox(info, false);
      info->damageKnown = true;
      info->damage = {{0, 0, w_, h_}};
      return;
    }
    DrawBox(info, true);
  }

  // A box crossing the picture, its content changing every frame.
  void DrawBox(FrameInfo* info, bool restore) {
    const int bw = std::max(8, w_ / 8) & ~1, bh = std::max(8, h_ / 6) & ~1;
    const int span = std::max(1, w_ - bw);
    const int pos = static_cast<int>((frame_ * 8) % (2 * span));
    const int x = pos < span ? pos : 2 * span - pos;
    const int y = (h_ - bh) / 2;
    Rect now{x, y, x + bw, y + bh};
    if (restore && hadBox_) {
      for (int yy = lastBox_.top; yy < lastBox_.bottom; ++yy) {
        const size_t off = (static_cast<size_t>(yy) * w_ + lastBox_.left) * 4;
        std::copy_n(&background_[off], static_cast<size_t>(lastBox_.right - lastBox_.left) * 4, &pixels_[off]);
      }
    }
    for (int yy = now.top; yy < now.bottom; ++yy) {
      for (int xx = now.left; xx < now.right; ++xx) {
        uint8_t* p = &pixels_[(static_cast<size_t>(yy) * w_ + xx) * 4];
        const int t = static_cast<int>(frame_ & 255);
        p[0] = static_cast<uint8_t>((xx - now.left) * 2 + t);
        p[1] = static_cast<uint8_t>((yy - now.top) * 2);
        p[2] = static_cast<uint8_t>(255 - t);
        p[3] = 255;
      }
    }
    info->damageKnown = true;
    info->damage.push_back(now);
    if (hadBox_) info->damage.push_back(lastBox_);
    lastBox_ = now;
    hadBox_ = true;
  }

  int w_, h_, fps_;
  SyntheticAnimation animation_;
  std::vector<uint8_t> background_, pixels_;
  int64_t start_ = 0, next_ = 0;
  int64_t frame_ = 0;
  Rect lastBox_;
  bool hadBox_ = false;
};

}  // namespace

std::unique_ptr<FrameSource> MakeSyntheticSource(int width, int height, int fps, SyntheticAnimation animation) {
  return std::make_unique<SyntheticSource>(width, height, fps, animation);
}

}  // namespace shs
