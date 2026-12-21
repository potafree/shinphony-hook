// The pointer shape pipeline: SPA bitmaps to RGBA, the 64x64 (video pixel)
// cap with a 2x PNG, alpha-weighted scaling, PNG bytes that decode back
// (libpng), and no new PNG for a shape seen before.
#include <png.h>
#include <spa/param/video/raw.h>

#include <cstring>
#include <vector>

#include "check.h"
#include "screen_host/cursor_linux.h"
#include "screen_host/session.h"

namespace {

using Bytes = std::vector<uint8_t>;

shs::CursorBitmap Solid(int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  shs::CursorBitmap c;
  c.width = w;
  c.height = h;
  for (int i = 0; i < w * h; ++i) c.rgba.insert(c.rgba.end(), {r, g, b, a});
  return c;
}

bool DecodePng(const Bytes& png, shs::CursorBitmap* out) {
  png_image image;
  std::memset(&image, 0, sizeof image);
  image.version = PNG_IMAGE_VERSION;
  if (!png_image_begin_read_from_memory(&image, png.data(), png.size())) return false;
  image.format = PNG_FORMAT_RGBA;
  out->width = static_cast<int>(image.width);
  out->height = static_cast<int>(image.height);
  out->rgba.resize(PNG_IMAGE_SIZE(image));
  return png_image_finish_read(&image, nullptr, out->rgba.data(), 0, nullptr) != 0;
}

}  // namespace

TEST(CursorFromSpaFormats) {
  // Two pixels with a stride of 12 (4 bytes of padding).
  const uint8_t px[12] = {10, 20, 30, 40, 50, 60, 70, 80, 0xEE, 0xEE, 0xEE, 0xEE};
  shs::CursorBitmap c = shs::CursorFromSpa(SPA_VIDEO_FORMAT_BGRA, 2, 1, 12, px, sizeof px);
  CHECK((c.width == 2 && c.rgba == Bytes{30, 20, 10, 40, 70, 60, 50, 80}));
  c = shs::CursorFromSpa(SPA_VIDEO_FORMAT_RGBA, 2, 1, 12, px, sizeof px);
  CHECK((c.rgba == Bytes{10, 20, 30, 40, 50, 60, 70, 80}));
  c = shs::CursorFromSpa(SPA_VIDEO_FORMAT_ARGB, 2, 1, 12, px, sizeof px);
  CHECK((c.rgba == Bytes{20, 30, 40, 10, 60, 70, 80, 50}));
  c = shs::CursorFromSpa(SPA_VIDEO_FORMAT_ABGR, 2, 1, 12, px, sizeof px);
  CHECK((c.rgba == Bytes{40, 30, 20, 10, 80, 70, 60, 50}));
  c = shs::CursorFromSpa(SPA_VIDEO_FORMAT_BGRx, 2, 1, 12, px, sizeof px);
  CHECK((c.rgba == Bytes{30, 20, 10, 255, 70, 60, 50, 255}));
  // Two rows: the second starts at the stride.
  const uint8_t two[16] = {1, 2, 3, 4, 9, 9, 9, 9, 5, 6, 7, 8, 9, 9, 9, 9};
  c = shs::CursorFromSpa(SPA_VIDEO_FORMAT_RGBA, 1, 2, 8, two, sizeof two);
  CHECK((c.height == 2 && c.rgba == Bytes{1, 2, 3, 4, 5, 6, 7, 8}));
  // Unknown format, short buffer, bad stride: nothing.
  CHECK(shs::CursorFromSpa(SPA_VIDEO_FORMAT_NV12, 2, 1, 12, px, sizeof px).rgba.empty());
  CHECK(shs::CursorFromSpa(SPA_VIDEO_FORMAT_RGBA, 2, 2, 12, px, sizeof px).rgba.empty());
  CHECK(shs::CursorFromSpa(SPA_VIDEO_FORMAT_RGBA, 2, 1, 4, px, sizeof px).rgba.empty());
}

TEST(CursorPlanCapsAt64PointsWithA2xPng) {
  // 48x48 bitmap of a 2560x1440 stream shown at 1280x720: 24x24 points, the
  // PNG keeps the 48x48 bitmap (2x).
  shs::CursorPlan p = shs::PlanCursor(48, 48, 8, 4, 2560, 1440, 1280, 720);
  CHECK(p.width == 24 && p.height == 24 && p.hotX == 4 && p.hotY == 2);
  CHECK(p.pngWidth == 48 && p.pngHeight == 48);
  // Same size: the PNG is never larger than the bitmap.
  p = shs::PlanCursor(32, 32, 1, 1, 1920, 1080, 1920, 1080);
  CHECK(p.width == 32 && p.pngWidth == 32);
  // A 256x128 bitmap at full size: capped to 64x32, PNG 128x64.
  p = shs::PlanCursor(256, 128, 128, 64, 1920, 1080, 1920, 1080);
  CHECK(p.width == 64 && p.height == 32 && p.hotX == 32 && p.hotY == 16);
  CHECK(p.pngWidth == 128 && p.pngHeight == 64);
  // The hot spot stays inside.
  p = shs::PlanCursor(32, 32, 31, 31, 1920, 1080, 960, 540);
  CHECK(p.hotX < p.width && p.hotY < p.height);
  CHECK(shs::PlanCursor(0, 32, 0, 0, 1920, 1080, 1920, 1080).width == 0);
}

TEST(CursorScaleAveragesWithAlpha) {
  // Opaque red next to fully transparent green: the average is red at half
  // alpha, not a dark mix.
  shs::CursorBitmap in;
  in.width = 2;
  in.height = 1;
  in.rgba = {255, 0, 0, 255, 0, 255, 0, 0};
  const shs::CursorBitmap out = shs::ScaleCursor(in, 1, 1);
  CHECK(out.width == 1 && out.rgba.size() == 4);
  CHECK(out.rgba.size() == 4 && out.rgba[0] == 255 && out.rgba[1] == 0 && out.rgba[3] >= 127 && out.rgba[3] <= 128);
  const shs::CursorBitmap same = shs::ScaleCursor(Solid(4, 4, 1, 2, 3, 4), 4, 4);
  CHECK(same.rgba == Solid(4, 4, 1, 2, 3, 4).rgba);
  const shs::CursorBitmap half = shs::ScaleCursor(Solid(64, 64, 9, 8, 7, 255), 32, 32);
  CHECK(half.width == 32 && half.rgba == Solid(32, 32, 9, 8, 7, 255).rgba);
}

TEST(CursorPngDecodesBack) {
  shs::CursorBitmap in = Solid(3, 2, 200, 100, 50, 255);
  in.rgba[3] = 0;  // one transparent pixel
  const Bytes png = shs::EncodePng(in);
  CHECK(png.size() > 8 && png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
  shs::CursorBitmap back;
  CHECK(DecodePng(png, &back));
  CHECK(back.width == 3 && back.height == 2 && back.rgba == in.rgba);
  CHECK(shs::EncodePng(shs::CursorBitmap{}).empty());
}

TEST(CursorImagesSkipShapesSeenBefore) {
  shs::CursorImages images;
  const shs::CursorBitmap arrow = Solid(32, 32, 0, 0, 0, 255), beam = Solid(16, 32, 255, 255, 255, 255);
  auto a = images.Update(arrow, 1, 1, 1920, 1080, 1920, 1080);
  CHECK(a && a->width == 32 && a->height == 32 && !a->png.empty());
  CHECK(!images.Update(arrow, 1, 1, 1920, 1080, 1920, 1080));  // unchanged: nothing
  auto b = images.Update(beam, 8, 16, 1920, 1080, 1920, 1080);
  CHECK(b && b->width == 16 && b->hotX == 8);
  // Back to the arrow: the same PNG (the session sends CursorShape for its
  // Fnv1a id) without encoding it again.
  auto again = images.Update(arrow, 1, 1, 1920, 1080, 1920, 1080);
  CHECK(again && a && again->png == a->png && shs::Fnv1a(again->png) == shs::Fnv1a(a->png));
  CHECK(images.encodes() == 2);
  // Another video size is another image.
  auto small = images.Update(arrow, 1, 1, 1920, 1080, 960, 540);
  CHECK(small && small->width == 16 && images.encodes() == 3);
  CHECK(!images.Update(shs::CursorBitmap{}, 0, 0, 1920, 1080, 1920, 1080));
}
