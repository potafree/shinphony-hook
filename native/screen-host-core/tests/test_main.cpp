// Unit tests for the platform-independent screen host core.
// No test framework: each CHECK prints the failing expression and the runner
// exits non-zero when any check failed.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "check.h"
#include "screen_host/nal.h"
#include "screen_host/video_math.h"

namespace {

using Bytes = std::vector<uint8_t>;

Bytes Cat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
  return out;
}

TEST(TestFitSize) {
  using shs::FitSize;
  // No limit: native size, even.
  auto s = FitSize(2560, 1440, 0, 0);
  CHECK(s.width == 2560 && s.height == 1440);
  // 1080p cap keeps the aspect ratio.
  s = FitSize(2560, 1440, 1920, 1080);
  CHECK(s.width == 1920 && s.height == 1080);
  // Never upscales.
  s = FitSize(1280, 720, 1920, 1080);
  CHECK(s.width == 1280 && s.height == 720);
  // One side only.
  s = FitSize(2560, 1600, 1280, 0);
  CHECK(s.width == 1280 && s.height == 800);
  // Odd results round down to even.
  s = FitSize(1001, 667, 0, 0);
  CHECK(s.width == 1000 && s.height == 666);
  // Hard cap of 3840 on the long side.
  s = FitSize(7680, 4320, 0, 0);
  CHECK(s.width == 3840 && s.height == 2160);
  // Degenerate input never goes below 2x2.
  s = FitSize(1, 1, 0, 0);
  CHECK(s.width == 2 && s.height == 2);
}

TEST(TestSplitAnnexB) {
  const Bytes a = {0x40, 0x01, 0xAA};
  const Bytes b = {0x42, 0x01, 0xBB, 0xCC};
  const Bytes c = {0x26, 0x01, 0x00, 0x00, 0x02, 0xDD};  // 00 00 02 inside is not a start code
  // Mixed 4- and 3-byte start codes.
  Bytes stream = Cat({{0, 0, 0, 1}, a, {0, 0, 1}, b, {0, 0, 0, 1}, c});
  auto nals = shs::SplitAnnexB(stream.data(), stream.size());
  CHECK(nals.size() == 3);
  if (nals.size() == 3) {
    CHECK(Bytes(nals[0].data, nals[0].data + nals[0].size) == a);
    CHECK(Bytes(nals[1].data, nals[1].data + nals[1].size) == b);
    CHECK(Bytes(nals[2].data, nals[2].data + nals[2].size) == c);
  }
  // Trailing zero bytes before the next start code belong to no NAL.
  stream = Cat({{0, 0, 0, 1}, a, {0, 0, 0, 0, 1}, b});
  nals = shs::SplitAnnexB(stream.data(), stream.size());
  CHECK(nals.size() == 2);
  if (nals.size() == 2) {
    CHECK(Bytes(nals[0].data, nals[0].data + nals[0].size) == a);
  }
  // No start code at all: nothing.
  stream = {0x12, 0x34};
  CHECK(shs::SplitAnnexB(stream.data(), stream.size()).empty());
}

TEST(TestPackHevc) {
  const Bytes vps = {0x40, 0x01, 0x01};
  const Bytes sps = {0x42, 0x01, 0x02};
  const Bytes pps = {0x44, 0x01, 0x03};
  const Bytes aud = {0x46, 0x01, 0x50};          // access unit delimiter: dropped
  const Bytes idr = {0x26, 0x01, 0xAF, 0x09};    // IDR_W_RADL
  Bytes stream = Cat({{0, 0, 0, 1}, aud, {0, 0, 0, 1}, vps, {0, 0, 0, 1}, sps,
                      {0, 0, 0, 1}, pps, {0, 0, 0, 1}, idr});
  auto packed = shs::PackAccessUnit(shs::Codec::kHevc, stream.data(), stream.size());
  CHECK(packed.parameterSets.size() == 3);
  if (packed.parameterSets.size() == 3) {
    CHECK(packed.parameterSets[0] == vps);
    CHECK(packed.parameterSets[1] == sps);
    CHECK(packed.parameterSets[2] == pps);
  }
  CHECK(packed.keyframe);
  CHECK(packed.sample == Cat({{0, 0, 0, 4}, idr}));

  const Bytes trail = {0x02, 0x01, 0x77};  // TRAIL_R
  stream = Cat({{0, 0, 0, 1}, trail});
  packed = shs::PackAccessUnit(shs::Codec::kHevc, stream.data(), stream.size());
  CHECK(packed.parameterSets.empty());
  CHECK(!packed.keyframe);
  CHECK(packed.sample == Cat({{0, 0, 0, 3}, trail}));
}

TEST(TestPackH264) {
  const Bytes sps = {0x67, 0x64, 0x00, 0x28};
  const Bytes pps = {0x68, 0xEE, 0x3C};
  const Bytes sei = {0x06, 0x05, 0x01};   // SEI is kept
  const Bytes idr = {0x65, 0x88, 0x80};
  const Bytes aud = {0x09, 0xF0};         // dropped
  Bytes stream = Cat({{0, 0, 0, 1}, aud, {0, 0, 0, 1}, sps, {0, 0, 1}, pps,
                      {0, 0, 1}, sei, {0, 0, 0, 1}, idr});
  auto packed = shs::PackAccessUnit(shs::Codec::kH264, stream.data(), stream.size());
  CHECK(packed.parameterSets.size() == 2);
  CHECK(packed.keyframe);
  CHECK(packed.sample == Cat({{0, 0, 0, 3}, sei, {0, 0, 0, 3}, idr}));

  const Bytes slice = {0x41, 0x9A, 0x80};
  stream = Cat({{0, 0, 1}, slice});
  packed = shs::PackAccessUnit(shs::Codec::kH264, stream.data(), stream.size());
  CHECK(!packed.keyframe);
  CHECK(packed.sample == Cat({{0, 0, 0, 3}, slice}));
}

TEST(TestPercentile) {
  std::vector<double> v = {5, 1, 4, 2, 3};
  CHECK(shs::Percentile(v, 50) == 3);
  CHECK(shs::Percentile(v, 0) == 1);
  CHECK(shs::Percentile(v, 100) == 5);
  std::vector<double> empty;
  CHECK(shs::Percentile(empty, 95) == 0);
}

TEST(TestChangedRowShare) {
  using shs::Rect;
  CHECK(shs::ChangedRowShare({}, 100) == 0.0);
  CHECK(shs::ChangedRowShare({Rect{0, 0, 10, 10}}, 100) == 0.1);
  // Overlapping rows count once; columns do not matter.
  CHECK(shs::ChangedRowShare({Rect{0, 0, 10, 10}, Rect{50, 5, 60, 20}}, 100) == 0.2);
  // Clipped to the picture.
  CHECK(shs::ChangedRowShare({Rect{0, -5, 10, 5}, Rect{0, 95, 10, 200}}, 100) == 0.1);
  CHECK(shs::ChangedRowShare({Rect{0, 0, 10, 10}}, 0) == 0.0);
}

}  // namespace
