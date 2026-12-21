// BT.709 limited-range conversion, crop and box scaling on the CPU.
#include <cstdlib>

#include "check.h"
#include "screen_host/color.h"
#include "screen_host/frame_source.h"

namespace {

bool Near(int a, int b, int tol = 1) { return std::abs(a - b) <= tol; }

TEST(Bt709LimitedRangeColours) {
  auto c = shs::RgbToYuv709(255, 255, 255);
  CHECK(c.y == 235 && c.u == 128 && c.v == 128);
  c = shs::RgbToYuv709(0, 0, 0);
  CHECK(c.y == 16 && c.u == 128 && c.v == 128);
  // BT.709 (BT.601 would give red Y 81, U 90).
  c = shs::RgbToYuv709(255, 0, 0);
  CHECK(Near(c.y, 63) && Near(c.u, 102) && Near(c.v, 240));
  c = shs::RgbToYuv709(0, 255, 0);
  CHECK(Near(c.y, 173) && Near(c.u, 42) && Near(c.v, 26));
  c = shs::RgbToYuv709(0, 0, 255);
  CHECK(Near(c.y, 32) && Near(c.u, 240) && Near(c.v, 118));
}

// Left half red, right half blue.
std::vector<uint8_t> Halves(int w, int h) {
  std::vector<uint8_t> px;
  shs::FillBgrx(&px, w, h, 255, 0, 0);
  for (int y = 0; y < h; ++y) {
    for (int x = w / 2; x < w; ++x) {
      uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
      p[0] = 255;
      p[1] = 0;
      p[2] = 0;
    }
  }
  return px;
}

TEST(I420CropAndScale) {
  const int w = 64, h = 32;
  const auto px = Halves(w, h);
  shs::Picture pic;
  pic.width = w;
  pic.height = h;
  pic.stride = w * 4;
  pic.data = px.data();
  shs::I420 out;
  // 1:1, the whole picture.
  out.Resize(w, h);
  shs::ConvertToI420(pic, {0, 0, w, h}, &out);
  CHECK(Near(out.y[0], 63) && Near(out.y[w - 1], 32));
  CHECK(Near(out.u[0], 102) && Near(out.u[w / 2 - 1], 240));
  // The right half, scaled down 2x: all blue.
  out.Resize(16, 16);
  shs::ConvertToI420(pic, {32, 0, 64, 32}, &out);
  bool allBlue = true;
  for (uint8_t y : out.y) allBlue &= Near(y, 32);
  for (uint8_t u : out.u) allBlue &= Near(u, 240);
  CHECK(allBlue);
  // A 1-pixel black/white checker shrunk 2x averages to the middle grey.
  std::vector<uint8_t> chk(static_cast<size_t>(w) * h * 4);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const uint8_t v = ((x + y) & 1) ? 255 : 0;
      uint8_t* p = &chk[(static_cast<size_t>(y) * w + x) * 4];
      p[0] = p[1] = p[2] = v;
    }
  }
  pic.data = chk.data();
  out.Resize(w / 2, h / 2);
  shs::ConvertToI420(pic, {0, 0, w, h}, &out);
  CHECK(Near(out.y[5], shs::RgbToYuv709(128, 128, 128).y, 2));
}

}  // namespace
