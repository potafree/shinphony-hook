// The VA-API encoder on synthetic pictures, when this machine has a render
// node with an encoder (skipped otherwise, as on CI runners): HEVC and
// H.264, BT.709 limited range in the VUI (and in the pixels, decoded with
// OpenH264 for H.264), crop for regions, keyframes and refine.
#include <cstdio>

#include "check.h"
#include "encoder_checks.h"
#include "screen_host/bitstream.h"
#include "screen_host/nal.h"
#include "test_util.h"

namespace {

using namespace shs_test;

std::unique_ptr<shs::VideoEncoder> Open(shs::CodecPreference codec, int srcW, int srcH, shs::Rect crop, int w, int h) {
  shs::EncoderConfig c;
  c.codec = codec;
  c.sourceWidth = srcW;
  c.sourceHeight = srcH;
  c.crop = crop;
  c.width = w;
  c.height = h;
  c.fps = 60;
  c.bitsPerSecond = 4'000'000;
  auto enc = shs::MakeVaapiEncoder();
  std::string error;
  if (!enc->Init(c, &error)) {
    std::printf("skip VA-API %s: %s\n", codec == shs::CodecPreference::kHevc ? "HEVC" : "H.264", error.c_str());
    return nullptr;
  }
  return enc;
}

TEST(VaapiSelfTest) {
  if (shs::RenderNodes().empty()) {
    std::printf("skip VA-API: no /dev/dri/renderD128..135\n");
    return;
  }
  for (auto codec : {shs::CodecPreference::kHevc, shs::CodecPreference::kH264}) {
    const bool hevc = codec == shs::CodecPreference::kHevc;
    const int w = 640, h = 360;
    auto px = RedBlue(w, h);
    auto enc = Open(codec, w, h, {}, w, h);
    if (!enc) continue;
    std::printf("VA-API %s: %s\n", hevc ? "HEVC" : "H.264", enc->name().c_str());
    CHECK(enc->codec() == (hevc ? shs::Codec::kHevc : shs::Codec::kH264));
    CHECK(enc->width() == w && enc->height() == h);
    shs::EncodedPicture first, ep;
    CHECK(enc->Encode(Memory(px, w, h), false, &first) && first.keyframe);
    const Bytes sps = FindNal(first.annexB, hevc, hevc ? 33 : 7);
    auto info = hevc ? shs::bits::ParseHevcSps(sps.data(), sps.size()) : shs::bits::ParseH264Sps(sps.data(), sps.size());
    CHECK(info && info->width == w && info->height == h);
    if (info) {
      CHECK(info->vuiPresent && info->vui.colourDescriptionPresent && !info->vui.fullRange);
      CHECK(info->vui.primaries == 1 && info->vui.transfer == 1 && info->vui.matrix == 1);
      CHECK(info->vui.bitstreamRestriction);
    }
    if (hevc) CHECK(!FindNal(first.annexB, true, 19).empty());  // IDR_W_RADL
    const auto packed = shs::PackAccessUnit(enc->codec(), first.annexB.data(), first.annexB.size());
    CHECK(packed.keyframe && packed.parameterSets.size() == (hevc ? 3u : 2u));
    px[1000] ^= 0x40;
    CHECK(enc->Encode(Memory(px, w, h), false, &ep) && !ep.keyframe);
    if (hevc) CHECK(!FindNal(ep.annexB, true, 1).empty());  // TRAIL_R
    CHECK(enc->EncodeRefine(&ep) && ep.keyframe);
    px[2000] ^= 0x40;
    CHECK(enc->Encode(Memory(px, w, h), false, &ep) && !ep.keyframe);
    CHECK(enc->Encode(Memory(px, w, h), true, &ep) && ep.keyframe);
    if (!hevc) {
      H264Decoder dec;
      DecodedPicture pic;
      CHECK(dec.Decode(first.annexB, &pic));
      CHECK(pic.width == w && pic.height == h);
      if (pic.width == w) {
        std::printf("VA-API H.264 red %d/%d/%d blue %d/%d/%d\n", pic.Y(80, 180), pic.U(80, 180), pic.V(80, 180),
                    pic.Y(560, 180), pic.U(560, 180), pic.V(560, 180));
        CHECK(Near(pic.Y(80, 180), 63, 4) && Near(pic.U(80, 180), 102, 4) && Near(pic.V(80, 180), 240, 4));
        CHECK(Near(pic.Y(560, 180), 32, 4) && Near(pic.U(560, 180), 240, 4) && Near(pic.V(560, 180), 118, 4));
      }
      // A region: the blue half, scaled down.
      auto region = Open(codec, w, h, {320, 0, 640, 360}, 160, 180);
      if (region) {
        shs::EncodedPicture rp;
        CHECK(region->Encode(Memory(px, w, h), true, &rp));
        H264Decoder d2;
        DecodedPicture rpic;
        CHECK(d2.Decode(rp.annexB, &rpic));
        CHECK(rpic.width == 160 && rpic.height == 180);
        if (rpic.width == 160) CHECK(Near(rpic.Y(80, 90), 32, 4) && Near(rpic.U(80, 90), 240, 4));
      }
    } else {
      // HEVC sizes are whole 8x8 blocks.
      auto odd = Open(codec, w, h, {}, 634, 358);
      if (odd) CHECK(odd->width() == 632 && odd->height() == 352);
    }
  }
}

}  // namespace
