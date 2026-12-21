#include "screen_host/color.h"

#include <algorithm>

namespace shs {

void I420::Resize(int w, int h) {
  width = w;
  height = h;
  y.resize(static_cast<size_t>(w) * h);
  u.resize(static_cast<size_t>(w / 2) * (h / 2));
  v.resize(static_cast<size_t>(w / 2) * (h / 2));
}

// ITU-R BT.709: Kr 0.2126, Kb 0.0722; luma scaled to 219 steps from 16,
// chroma to 224 steps around 128; coefficients x 65536.
Yuv RgbToYuv709(int r, int g, int b) {
  const int y = 16 + ((11966 * r + 40254 * g + 4064 * b + 32768) >> 16);
  const int u = 128 + ((-6597 * r - 22187 * g + 28784 * b + 32768) >> 16);
  const int v = 128 + ((28784 * r - 26148 * g - 2636 * b + 32768) >> 16);
  return {std::clamp(y, 16, 235), std::clamp(u, 16, 240), std::clamp(v, 16, 240)};
}

namespace {

struct Channels {
  int r, g, b;
};

Channels Offsets(PixelFormat f) {
  switch (f) {
    case PixelFormat::kRGBx:
    case PixelFormat::kRGBA:
      return {0, 1, 2};
    case PixelFormat::kBGRx:
    case PixelFormat::kBGRA:
    default:
      return {2, 1, 0};
  }
}

// Source spans [first, last) of n output samples over len source samples
// from start: each output sample averages its own part of the source.
void Spans(int start, int len, int n, std::vector<int>* first, std::vector<int>* last) {
  first->resize(static_cast<size_t>(n));
  last->resize(static_cast<size_t>(n));
  for (int i = 0; i < n; ++i) {
    int a = start + static_cast<int>(int64_t{i} * len / n);
    int b = start + static_cast<int>(int64_t{i + 1} * len / n);
    if (b <= a) b = a + 1;
    (*first)[static_cast<size_t>(i)] = a;
    (*last)[static_cast<size_t>(i)] = std::min(b, start + len);
  }
}

}  // namespace

void ConvertToI420(const Picture& src, const Rect& crop, I420* out) {
  const int ow = out->width, oh = out->height;
  if (!src.data || ow < 2 || oh < 2) return;
  const Channels ch = Offsets(src.format);
  const int cw = crop.right - crop.left, chh = crop.bottom - crop.top;
  std::vector<int> x0, x1, y0, y1;
  Spans(crop.left, cw, ow, &x0, &x1);
  Spans(crop.top, chh, oh, &y0, &y1);
  // One output row pair as RGB, then Y per pixel and Cb/Cr per 2x2.
  std::vector<int> rgb(static_cast<size_t>(ow) * 2 * 3);
  const bool oneToOne = cw == ow && chh == oh;
  for (int oy = 0; oy < oh; oy += 2) {
    for (int k = 0; k < 2; ++k) {
      int* dst = rgb.data() + static_cast<size_t>(k) * ow * 3;
      const int row = oy + k;
      if (oneToOne) {
        const uint8_t* s = src.data + static_cast<size_t>(crop.top + row) * src.stride + static_cast<size_t>(crop.left) * 4;
        for (int x = 0; x < ow; ++x, s += 4, dst += 3) {
          dst[0] = s[ch.r];
          dst[1] = s[ch.g];
          dst[2] = s[ch.b];
        }
        continue;
      }
      const int ya = y0[static_cast<size_t>(row)], yb = y1[static_cast<size_t>(row)];
      for (int x = 0; x < ow; ++x, dst += 3) {
        const int xa = x0[static_cast<size_t>(x)], xb = x1[static_cast<size_t>(x)];
        int sr = 0, sg = 0, sb = 0;
        for (int sy = ya; sy < yb; ++sy) {
          const uint8_t* s = src.data + static_cast<size_t>(sy) * src.stride + static_cast<size_t>(xa) * 4;
          for (int sx = xa; sx < xb; ++sx, s += 4) {
            sr += s[ch.r];
            sg += s[ch.g];
            sb += s[ch.b];
          }
        }
        const int n = (yb - ya) * (xb - xa);
        dst[0] = (sr + n / 2) / n;
        dst[1] = (sg + n / 2) / n;
        dst[2] = (sb + n / 2) / n;
      }
    }
    uint8_t* yRow0 = out->y.data() + static_cast<size_t>(oy) * ow;
    uint8_t* yRow1 = yRow0 + ow;
    uint8_t* uRow = out->u.data() + static_cast<size_t>(oy / 2) * (ow / 2);
    uint8_t* vRow = out->v.data() + static_cast<size_t>(oy / 2) * (ow / 2);
    const int* r0 = rgb.data();
    const int* r1 = rgb.data() + static_cast<size_t>(ow) * 3;
    for (int x = 0; x < ow; ++x) {
      yRow0[x] = static_cast<uint8_t>(RgbToYuv709(r0[x * 3], r0[x * 3 + 1], r0[x * 3 + 2]).y);
      yRow1[x] = static_cast<uint8_t>(RgbToYuv709(r1[x * 3], r1[x * 3 + 1], r1[x * 3 + 2]).y);
    }
    for (int x = 0; x < ow / 2; ++x) {
      const int i = x * 6;
      const int r = (r0[i] + r0[i + 3] + r1[i] + r1[i + 3] + 2) / 4;
      const int g = (r0[i + 1] + r0[i + 4] + r1[i + 1] + r1[i + 4] + 2) / 4;
      const int b = (r0[i + 2] + r0[i + 5] + r1[i + 2] + r1[i + 5] + 2) / 4;
      const Yuv c = RgbToYuv709(r, g, b);
      uRow[x] = static_cast<uint8_t>(c.u);
      vRow[x] = static_cast<uint8_t>(c.v);
    }
  }
}

}  // namespace shs
