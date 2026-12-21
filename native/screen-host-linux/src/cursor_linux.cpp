#include "screen_host/cursor_linux.h"

#include <png.h>
#include <spa/param/video/raw.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "screen_host/session.h"

namespace shs {

CursorBitmap CursorFromSpa(uint32_t format, int width, int height, int stride, const uint8_t* px, size_t size) {
  CursorBitmap out;
  if (width <= 0 || height <= 0 || width > 1024 || height > 1024 || stride < width * 4 || !px) return out;
  if (size < static_cast<size_t>(stride) * static_cast<size_t>(height - 1) + static_cast<size_t>(width) * 4) return out;
  // Byte positions of R, G, B, A (A < 0: opaque).
  int r, g, b, a;
  switch (format) {
    case SPA_VIDEO_FORMAT_RGBA: r = 0, g = 1, b = 2, a = 3; break;
    case SPA_VIDEO_FORMAT_BGRA: r = 2, g = 1, b = 0, a = 3; break;
    case SPA_VIDEO_FORMAT_ARGB: r = 1, g = 2, b = 3, a = 0; break;
    case SPA_VIDEO_FORMAT_ABGR: r = 3, g = 2, b = 1, a = 0; break;
    case SPA_VIDEO_FORMAT_RGBx: r = 0, g = 1, b = 2, a = -1; break;
    case SPA_VIDEO_FORMAT_BGRx: r = 2, g = 1, b = 0, a = -1; break;
    case SPA_VIDEO_FORMAT_xRGB: r = 1, g = 2, b = 3, a = -1; break;
    case SPA_VIDEO_FORMAT_xBGR: r = 3, g = 2, b = 1, a = -1; break;
    default: return out;
  }
  out.width = width;
  out.height = height;
  out.rgba.resize(static_cast<size_t>(width) * height * 4);
  for (int y = 0; y < height; ++y) {
    const uint8_t* s = px + static_cast<size_t>(y) * stride;
    uint8_t* d = &out.rgba[static_cast<size_t>(y) * width * 4];
    for (int x = 0; x < width; ++x, s += 4, d += 4) {
      d[0] = s[r];
      d[1] = s[g];
      d[2] = s[b];
      d[3] = a < 0 ? 0xFF : s[a];
    }
  }
  return out;
}

CursorPlan PlanCursor(int bw, int bh, int hotX, int hotY, int streamW, int streamH, int videoW, int videoH) {
  CursorPlan p;
  if (bw <= 0 || bh <= 0 || streamW <= 0 || streamH <= 0 || videoW <= 0 || videoH <= 0) return p;
  double sx = static_cast<double>(videoW) / streamW, sy = static_cast<double>(videoH) / streamH;
  double w = bw * sx, h = bh * sy;
  const double big = std::max(w, h);
  if (big > kCursorMaxSide) {
    const double f = kCursorMaxSide / big;
    w *= f, h *= f, sx *= f, sy *= f;
  }
  p.width = std::max(1, static_cast<int>(std::lround(w)));
  p.height = std::max(1, static_cast<int>(std::lround(h)));
  p.hotX = std::clamp(static_cast<int>(std::lround(hotX * sx)), 0, p.width - 1);
  p.hotY = std::clamp(static_cast<int>(std::lround(hotY * sy)), 0, p.height - 1);
  p.pngWidth = std::min(bw, p.width * 2);
  p.pngHeight = std::min(bh, p.height * 2);
  return p;
}

CursorBitmap ScaleCursor(const CursorBitmap& in, int width, int height) {
  if (width == in.width && height == in.height) return in;
  CursorBitmap out;
  if (width <= 0 || height <= 0 || in.width <= 0 || in.height <= 0) return out;
  out.width = width;
  out.height = height;
  out.rgba.assign(static_cast<size_t>(width) * height * 4, 0);
  for (int y = 0; y < height; ++y) {
    const double y0 = static_cast<double>(y) * in.height / height, y1 = static_cast<double>(y + 1) * in.height / height;
    for (int x = 0; x < width; ++x) {
      const double x0 = static_cast<double>(x) * in.width / width, x1 = static_cast<double>(x + 1) * in.width / width;
      double sum[4] = {0, 0, 0, 0}, area = 0;
      for (int sy = static_cast<int>(y0); sy < std::min(in.height, static_cast<int>(std::ceil(y1))); ++sy) {
        const double wy = std::min<double>(sy + 1, y1) - std::max<double>(sy, y0);
        for (int sx = static_cast<int>(x0); sx < std::min(in.width, static_cast<int>(std::ceil(x1))); ++sx) {
          const double wx = std::min<double>(sx + 1, x1) - std::max<double>(sx, x0);
          const double wgt = wx * wy;
          if (wgt <= 0) continue;
          const uint8_t* s = &in.rgba[(static_cast<size_t>(sy) * in.width + sx) * 4];
          const double al = s[3] / 255.0;
          sum[0] += s[0] * al * wgt;
          sum[1] += s[1] * al * wgt;
          sum[2] += s[2] * al * wgt;
          sum[3] += s[3] * wgt;
          area += wgt;
        }
      }
      uint8_t* d = &out.rgba[(static_cast<size_t>(y) * width + x) * 4];
      if (area <= 0 || sum[3] <= 0) continue;
      const double alpha = sum[3] / area;  // 0..255
      for (int c = 0; c < 3; ++c) {
        d[c] = static_cast<uint8_t>(std::clamp(std::lround(sum[c] / (alpha / 255.0) / area), 0L, 255L));
      }
      d[3] = static_cast<uint8_t>(std::clamp(std::lround(alpha), 0L, 255L));
    }
  }
  return out;
}

std::vector<uint8_t> EncodePng(const CursorBitmap& b) {
  std::vector<uint8_t> out;
  if (b.width <= 0 || b.height <= 0 || b.rgba.size() != static_cast<size_t>(b.width) * b.height * 4) return out;
  png_image image;
  std::memset(&image, 0, sizeof image);
  image.version = PNG_IMAGE_VERSION;
  image.width = static_cast<png_uint_32>(b.width);
  image.height = static_cast<png_uint_32>(b.height);
  image.format = PNG_FORMAT_RGBA;
  png_alloc_size_t size = 0;
  if (!png_image_write_get_memory_size(image, size, 0, b.rgba.data(), 0, nullptr)) return out;
  out.resize(size);
  if (!png_image_write_to_memory(&image, out.data(), &size, 0, b.rgba.data(), 0, nullptr)) {
    out.clear();
    return out;
  }
  out.resize(size);
  return out;
}

std::optional<CursorImages::Image> CursorImages::Update(const CursorBitmap& bitmap, int hotX, int hotY, int streamW,
                                                        int streamH, int videoW, int videoH) {
  if (bitmap.width <= 0 || bitmap.height <= 0) return std::nullopt;
  std::vector<uint8_t> key(bitmap.rgba);
  for (int v : {bitmap.width, bitmap.height, hotX, hotY, streamW, streamH, videoW, videoH}) {
    for (int i = 0; i < 4; ++i) key.push_back(static_cast<uint8_t>(static_cast<uint32_t>(v) >> (8 * i)));
  }
  const uint32_t id = Fnv1a(key);
  if (haveLast_ && id == last_) return std::nullopt;
  for (auto it = cache_.begin(); it != cache_.end(); ++it) {
    if (it->first == id) {
      cache_.splice(cache_.begin(), cache_, it);
      last_ = id;
      haveLast_ = true;
      return cache_.front().second;
    }
  }
  const CursorPlan p = PlanCursor(bitmap.width, bitmap.height, hotX, hotY, streamW, streamH, videoW, videoH);
  if (p.width <= 0) return std::nullopt;
  Image img;
  img.hotX = p.hotX;
  img.hotY = p.hotY;
  img.width = p.width;
  img.height = p.height;
  img.png = EncodePng(ScaleCursor(bitmap, p.pngWidth, p.pngHeight));
  ++encodes_;
  if (img.png.empty()) return std::nullopt;
  last_ = id;
  haveLast_ = true;
  cache_.emplace_front(id, img);
  if (cache_.size() > kCached) cache_.pop_back();
  return img;
}

}  // namespace shs
