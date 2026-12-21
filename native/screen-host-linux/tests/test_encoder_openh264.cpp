// The OpenH264 fallback on synthetic BGRx pictures, decoded back with
// OpenH264's decoder: BT.709 limited range in pixels and in the VUI, crop
// and scale for regions, keyframes, and refine.
#include "check.h"
#include "encoder_checks.h"
#include "screen_host/bitstream.h"
#include "screen_host/nal.h"
#include "test_util.h"

namespace {

using namespace shs_test;

shs::EncoderConfig Config(int srcW, int srcH, shs::Rect crop, int w, int h) {
  shs::EncoderConfig c;
  c.codec = shs::CodecPreference::kH264;
  c.sourceWidth = srcW;
  c.sourceHeight = srcH;
  c.crop = crop;
  c.width = w;
  c.height = h;
  c.fps = 30;
  c.bitsPerSecond = 2'000'000;
  return c;
}

TEST(OpenH264EncodesBt709LimitedRange) {
  const int w = 320, h = 240;
  const auto px = RedBlue(w, h);
  auto enc = shs::MakeOpenH264Encoder();
  std::string error;
  CHECK(enc->Init(Config(w, h, {}, w, h), &error));
  CHECK(enc->codec() == shs::Codec::kH264 && enc->width() == w && enc->height() == h);
  shs::EncodedPicture ep;
  CHECK(enc->Encode(Memory(px, w, h), true, &ep));
  CHECK(ep.keyframe);
  // Engine C's wire layout: parameter sets apart, length-prefixed NALs.
  const auto packed = shs::PackAccessUnit(shs::Codec::kH264, ep.annexB.data(), ep.annexB.size());
  CHECK(packed.keyframe && packed.parameterSets.size() == 2 && !packed.sample.empty());
  const Bytes sps = FindNal(ep.annexB, false, 7);
  auto info = shs::bits::ParseH264Sps(sps.data(), sps.size());
  CHECK(info && info->width == w && info->height == h);
  if (info) {
    CHECK(info->vuiPresent && info->vui.colourDescriptionPresent && !info->vui.fullRange);
    CHECK(info->vui.primaries == 1 && info->vui.transfer == 1 && info->vui.matrix == 1);
    CHECK(info->vui.maxNumReorderFrames == 0);
  }
  H264Decoder dec;
  DecodedPicture pic;
  CHECK(dec.Decode(ep.annexB, &pic));
  CHECK(pic.width == w && pic.height == h);
  if (pic.width == w) {
    CHECK(Near(pic.Y(40, 120), 63, 3) && Near(pic.U(40, 120), 102, 3) && Near(pic.V(40, 120), 240, 3));
    CHECK(Near(pic.Y(280, 120), 32, 3) && Near(pic.U(280, 120), 240, 3) && Near(pic.V(280, 120), 118, 3));
  }
}

TEST(OpenH264EncodesARegionCroppedAndScaled) {
  const int w = 640, h = 360;
  const auto px = RedBlue(w, h);
  auto enc = shs::MakeOpenH264Encoder();
  std::string error;
  // The blue right half at half size.
  CHECK(enc->Init(Config(w, h, {320, 0, 640, 360}, 160, 180), &error));
  shs::EncodedPicture ep;
  CHECK(enc->Encode(Memory(px, w, h), true, &ep));
  H264Decoder dec;
  DecodedPicture pic;
  CHECK(dec.Decode(ep.annexB, &pic));
  CHECK(pic.width == 160 && pic.height == 180);
  if (pic.width == 160) {
    CHECK(Near(pic.Y(2, 2), 32, 3) && Near(pic.U(2, 2), 240, 3));
    CHECK(Near(pic.Y(80, 90), 32, 3) && Near(pic.U(158, 178), 240, 3));
  }
}

TEST(OpenH264KeyframesAndRefine) {
  const int w = 320, h = 240;
  auto px = RedBlue(w, h);
  auto enc = shs::MakeOpenH264Encoder();
  std::string error;
  CHECK(enc->Init(Config(w, h, {}, w, h), &error));
  shs::EncodedPicture ep;
  CHECK(!enc->EncodeRefine(&ep));  // nothing to refine yet
  CHECK(enc->Encode(Memory(px, w, h), false, &ep) && ep.keyframe);  // the first is a keyframe anyway
  px[100] ^= 0x40;
  CHECK(enc->Encode(Memory(px, w, h), false, &ep) && !ep.keyframe);
  CHECK(enc->EncodeRefine(&ep) && ep.keyframe);
  // After the refine: P-frames again, a keyframe only when asked.
  px[200] ^= 0x40;
  CHECK(enc->Encode(Memory(px, w, h), false, &ep) && !ep.keyframe);
  enc->SetBitrate(1'000'000);
  px[300] ^= 0x40;
  CHECK(enc->Encode(Memory(px, w, h), true, &ep) && ep.keyframe);
}

TEST(EncoderFactoryFallsBackToOpenH264) {
  std::string log;
  shs::EncoderConfig c = Config(320, 240, {}, 320, 240);
  auto enc = shs::MakeEncoder(shs::EncoderKind::kOpenH264, c, &log);
  CHECK(enc && enc->name() == "openh264");
  c.codec = shs::CodecPreference::kHevc;
  CHECK(!shs::MakeEncoder(shs::EncoderKind::kOpenH264, c, &log));
}

}  // namespace
