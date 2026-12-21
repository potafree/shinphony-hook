// Not written yet: every picture is black.
#include "screen_host/color.h"

namespace shs {

void I420::Resize(int w, int h) {
  width = w;
  height = h;
  y.assign(static_cast<size_t>(w) * h, 0);
  u.assign(static_cast<size_t>(w / 2) * (h / 2), 0);
  v.assign(static_cast<size_t>(w / 2) * (h / 2), 0);
}
Yuv RgbToYuv709(int, int, int) { return {0, 0, 0}; }
void ConvertToI420(const Picture&, const Rect& crop, I420* out) { out->Resize(crop.right - crop.left, crop.bottom - crop.top); }

}  // namespace shs
