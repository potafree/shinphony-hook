#include "screen_host/video_math.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace shs {

Size FitSize(int srcW, int srcH, int maxW, int maxH) {
  const double w = std::max(2, srcW);
  const double h = std::max(2, srcH);
  const double capW = maxW > 0 ? maxW : 3840;
  const double capH = maxH > 0 ? maxH : 3840;
  const double scale = std::min({1.0, capW / w, capH / h, 3840 / w, 3840 / h});
  const int outW = static_cast<int>(w * scale) & ~1;
  const int outH = static_cast<int>(h * scale) & ~1;
  return {std::max(2, outW), std::max(2, outH)};
}

double ChangedRowShare(const std::vector<Rect>& rects, int height) {
  if (height <= 0) return 0;
  std::vector<bool> rows(static_cast<size_t>(height), false);
  int count = 0;
  for (const Rect& r : rects) {
    for (int y = std::max(0, r.top); y < std::min(height, r.bottom); ++y) {
      if (!rows[static_cast<size_t>(y)]) {
        rows[static_cast<size_t>(y)] = true;
        ++count;
      }
    }
  }
  return static_cast<double>(count) / height;
}

double ChangedRowShareIn(const std::vector<Rect>& rects, const Rect& area) {
  const int height = area.bottom - area.top;
  if (height <= 0 || area.right <= area.left) return 0;
  std::vector<Rect> inside;
  for (const Rect& r : rects) {
    if (r.right <= area.left || r.left >= area.right) continue;  // beside the area
    inside.push_back({0, r.top - area.top, 1, r.bottom - area.top});
  }
  return ChangedRowShare(inside, height);
}

RegionPlan PlanRegion(int x, int y, int w, int h, int fullW, int fullH, int displayW, int displayH, int maxW,
                      int maxH) {
  // The even part of the full picture (FitSize makes it even already).
  const int fw = std::max(2, fullW & ~1);
  const int fh = std::max(2, fullH & ~1);
  const int dw = displayW > 0 ? displayW : fw;
  const int dh = displayH > 0 ? displayH : fh;
  // Clamped into the picture, at least 2x2 ...
  const int rx = std::clamp(x, 0, fw - 2);
  const int ry = std::clamp(y, 0, fh - 2);
  const int rw = std::clamp(w, 2, fw - rx);
  const int rh = std::clamp(h, 2, fh - ry);
  // ... then widened to even edges, so it still covers the request.
  RegionPlan p;
  p.x = rx & ~1;
  p.y = ry & ~1;
  p.width = std::min(fw, (rx + rw + 1) & ~1) - p.x;
  p.height = std::min(fh, (ry + rh + 1) & ~1) - p.y;
  // Display pixels: outward to whole pixels, inside the display.
  const auto lo = [](int v, int num, int den) { return static_cast<int>(int64_t{v} * num / den); };
  const auto hi = [](int v, int num, int den) { return static_cast<int>((int64_t{v} * num + den - 1) / den); };
  p.source.left = std::clamp(lo(p.x, dw, fw), 0, dw);
  p.source.top = std::clamp(lo(p.y, dh, fh), 0, dh);
  p.source.right = std::clamp(hi(p.x + p.width, dw, fw), p.source.left, dw);
  p.source.bottom = std::clamp(hi(p.y + p.height, dh, fh), p.source.top, dh);
  p.output = FitSize(p.source.right - p.source.left, p.source.bottom - p.source.top, maxW, maxH);
  return p;
}

double Percentile(std::vector<double>& values, double p) {
  if (values.empty()) return 0;
  std::sort(values.begin(), values.end());
  const double clamped = std::clamp(p, 0.0, 100.0);
  size_t rank = static_cast<size_t>(std::ceil(clamped / 100.0 * values.size()));
  if (rank > 0) --rank;
  return values[std::min(rank, values.size() - 1)];
}

}  // namespace shs
