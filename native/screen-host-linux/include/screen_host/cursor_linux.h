// The pointer's shape from PipeWire's SPA_META_Cursor (spa/buffer/meta.h:
// spa_meta_cursor, spa_meta_bitmap) for engine C's CursorImage 0x88 /
// CursorShape 0x89: the bitmap as straight RGBA, its size and hot spot from
// stream pixels to video pixels (at most 64x64), the PNG at twice that
// (at most 128x128, never larger than the bitmap), libpng (libpng license).
// The session sends a shape it saw before as CursorShape (Fnv1a of the PNG);
// CursorImages also skips PNG encoding for a bitmap it saw before.
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <utility>
#include <vector>

namespace shs {

constexpr int kCursorMaxSide = 64;  // video pixels (points); the PNG is 2x

struct CursorBitmap {
  int width = 0, height = 0;
  std::vector<uint8_t> rgba;  // width * height * 4, straight alpha
};

// A spa_meta_bitmap's pixels (spa_video_format: RGBA, BGRA, ARGB, ABGR,
// RGBx, BGRx, xRGB, xBGR) as RGBA; empty for another format or a short
// buffer.
CursorBitmap CursorFromSpa(uint32_t spaFormat, int width, int height, int stride, const uint8_t* pixels,
                           size_t size);

struct CursorPlan {
  int width = 0, height = 0;  // video pixels
  int hotX = 0, hotY = 0;     // video pixels
  int pngWidth = 0, pngHeight = 0;
};
// A bitmapW x bitmapH cursor (hot spot in its pixels) of a streamW x
// streamH stream shown as videoW x videoH.
CursorPlan PlanCursor(int bitmapW, int bitmapH, int hotX, int hotY, int streamW, int streamH, int videoW, int videoH);

// Area-average scaling, weighted by alpha (no dark fringes).
CursorBitmap ScaleCursor(const CursorBitmap& in, int width, int height);

// 8-bit RGBA PNG; empty on failure.
std::vector<uint8_t> EncodePng(const CursorBitmap& bitmap);

class CursorImages {
 public:
  struct Image {
    int hotX = 0, hotY = 0, width = 0, height = 0;  // video pixels
    std::vector<uint8_t> png;
  };
  // The image for a new shape; nullopt when it is the shape reported last
  // (or it cannot be encoded). A shape seen before is not encoded again.
  std::optional<Image> Update(const CursorBitmap& bitmap, int hotX, int hotY, int streamW, int streamH, int videoW,
                              int videoH);
  // PNG encodings so far (tests).
  int encodes() const { return encodes_; }

 private:
  static constexpr size_t kCached = 16;
  uint32_t last_ = 0;
  bool haveLast_ = false;
  std::list<std::pair<uint32_t, Image>> cache_;  // most recent first
  int encodes_ = 0;
};

}  // namespace shs
