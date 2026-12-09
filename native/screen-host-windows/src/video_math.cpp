#include "screen_host/video_math.h"

#include <algorithm>
#include <cmath>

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

double ChangedRowShareIn(const std::vector<Rect>&, const Rect&) { return -1; }

RegionPlan PlanRegion(int, int, int, int, int, int, int, int, int, int) { return {}; }

double Percentile(std::vector<double>& values, double p) {
  if (values.empty()) return 0;
  std::sort(values.begin(), values.end());
  const double clamped = std::clamp(p, 0.0, 100.0);
  size_t rank = static_cast<size_t>(std::ceil(clamped / 100.0 * values.size()));
  if (rank > 0) --rank;
  return values[std::min(rank, values.size() - 1)];
}

}  // namespace shs
