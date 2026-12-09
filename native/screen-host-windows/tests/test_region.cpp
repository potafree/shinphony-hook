// Region (zoom) math: clamping, even alignment, the display crop and the
// encoded size.
#include "check.h"
#include "screen_host/video_math.h"

namespace {

using shs::PlanRegion;
using shs::Rect;
using shs::RegionPlan;
using shs::Size;

bool Is(const RegionPlan& p, int x, int y, int w, int h) {
  return p.x == x && p.y == y && p.width == w && p.height == h;
}

TEST(RegionAtNativeDensityOfADownscaledPicture) {
  // A 3840x2160 display sent as 1920x1080: the region is cropped at 2x.
  const RegionPlan p = PlanRegion(80, 60, 160, 120, 1920, 1080, 3840, 2160, 0, 0);
  CHECK(Is(p, 80, 60, 160, 120));
  CHECK((p.source == Rect{160, 120, 480, 360}));
  CHECK((p.output == Size{320, 240}));
}

TEST(RegionSameDensityWhenNotDownscaled) {
  const RegionPlan p = PlanRegion(100, 50, 640, 360, 2560, 1440, 2560, 1440, 0, 0);
  CHECK(Is(p, 100, 50, 640, 360));
  CHECK((p.source == Rect{100, 50, 740, 410}));
  CHECK((p.output == Size{640, 360}));
  // No display size given: the full picture's own pixels.
  CHECK(PlanRegion(100, 50, 640, 360, 2560, 1440, 0, 0, 0, 0) == p);
}

TEST(RegionIsEvenAndCoversTheRequest) {
  // Odd position and size: the even region around it.
  const RegionPlan p = PlanRegion(81, 61, 161, 121, 1920, 1080, 1920, 1080, 0, 0);
  CHECK(Is(p, 80, 60, 162, 122));
  CHECK(p.x % 2 == 0 && p.y % 2 == 0 && p.width % 2 == 0 && p.height % 2 == 0);
  CHECK(p.x <= 81 && p.y <= 61 && p.x + p.width >= 81 + 161 && p.y + p.height >= 61 + 121);
  CHECK((p.output == Size{162, 122}));
  // An odd full picture: the region stays inside its even part.
  const RegionPlan q = PlanRegion(0, 0, 1001, 667, 1001, 667, 1001, 667, 0, 0);
  CHECK(Is(q, 0, 0, 1000, 666));
}

TEST(RegionIsClampedToThePicture) {
  // Past the right and bottom edges: the last 2x2.
  CHECK(Is(PlanRegion(9999, 9999, 500, 500, 1920, 1080, 1920, 1080, 0, 0), 1918, 1078, 2, 2));
  // Wider than what is left.
  CHECK(Is(PlanRegion(1800, 0, 500, 100, 1920, 1080, 1920, 1080, 0, 0), 1800, 0, 120, 100));
  // Larger than the picture.
  CHECK(Is(PlanRegion(0, 0, 65535, 65535, 1920, 1080, 1920, 1080, 0, 0), 0, 0, 1920, 1080));
  // Degenerate size: at least 2x2.
  const RegionPlan tiny = PlanRegion(10, 10, 1, 0, 1920, 1080, 1920, 1080, 0, 0);
  CHECK(Is(tiny, 10, 10, 2, 2));
  CHECK((tiny.output == Size{2, 2}));
}

TEST(RegionCropStaysInsideTheDisplay) {
  // A full picture that is not an exact fraction of the display: 2560x1440
  // fitted in 1366x768 is 1364x768.
  const RegionPlan p = PlanRegion(1300, 700, 64, 68, 1364, 768, 2560, 1440, 0, 0);
  CHECK(p.source.left >= 0 && p.source.top >= 0 && p.source.right <= 2560 && p.source.bottom <= 1440);
  CHECK(p.source.right == 2560 && p.source.bottom == 1440);
  CHECK(p.output.width % 2 == 0 && p.output.height % 2 == 0);
  CHECK(p.output.width <= p.source.right - p.source.left && p.output.height <= p.source.bottom - p.source.top);
}

TEST(RegionOutputFitsTheClientLimitAnd3840) {
  // The whole picture as a region, at 2x: capped by the client's 1280x720.
  CHECK((PlanRegion(0, 0, 1920, 1080, 1920, 1080, 3840, 2160, 1280, 720).output == Size{1280, 720}));
  // One side limited.
  CHECK((PlanRegion(0, 0, 960, 540, 1920, 1080, 3840, 2160, 1000, 0).output == Size{1000, 562}));
  // No client limit: at most 3840 on either side.
  CHECK((PlanRegion(0, 0, 1920, 1080, 1920, 1080, 7680, 4320, 0, 0).output == Size{3840, 2160}));
  CHECK((PlanRegion(0, 0, 200, 1080, 1920, 1080, 7680, 4320, 0, 0).output.height == 3840));
}

TEST(ChangedRowShareInsideAnArea) {
  const Rect area{100, 100, 300, 200};  // 100 rows
  CHECK(shs::ChangedRowShareIn({}, area) == 0.0);
  CHECK(shs::ChangedRowShareIn({Rect{0, 0, 50, 50}}, area) == 0.0);       // above and left
  CHECK(shs::ChangedRowShareIn({Rect{0, 100, 100, 200}}, area) == 0.0);   // beside, same rows
  CHECK(shs::ChangedRowShareIn({Rect{150, 100, 160, 110}}, area) == 0.1);
  CHECK(shs::ChangedRowShareIn({Rect{0, 150, 1000, 1000}}, area) == 0.5);  // clipped
  CHECK(shs::ChangedRowShareIn({Rect{150, 100, 160, 110}, Rect{200, 105, 210, 120}}, area) == 0.2);
  CHECK(shs::ChangedRowShareIn({Rect{150, 100, 160, 110}}, Rect{0, 0, 0, 0}) == 0.0);
}

}  // namespace
