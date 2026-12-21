// CPU colour conversion for the software path: 32-bit RGB -> I420 (BT.709,
// limited range: Y 16-235, Cb/Cr 16-240), cropped and scaled with a box
// filter (an area average, which keeps small text readable when it shrinks).
#pragma once

#include <cstdint>
#include <vector>

#include "screen_host/picture.h"
#include "screen_host/video_math.h"

namespace shs {

struct I420 {
  int width = 0, height = 0;
  std::vector<uint8_t> y, u, v;  // width x height, (width/2) x (height/2) each
  void Resize(int w, int h);
};

// BT.709 limited range of one 8-bit RGB pixel.
struct Yuv {
  int y, u, v;
};
Yuv RgbToYuv709(int r, int g, int b);

// src (CPU) cropped to crop (inside the picture, at least 2x2), scaled to
// out->width x out->height (even, set by Resize).
void ConvertToI420(const Picture& src, const Rect& crop, I420* out);

}  // namespace shs
