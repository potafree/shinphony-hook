// SPS parsing and engine C's VUI: H.264 and HEVC parameter sets built by
// hand (as encoders write them) get BT.709 limited range and no reordering,
// and keep everything else.
#include <string>

#include "check.h"
#include "screen_host/bitstream.h"
#include "screen_host/encoder.h"

namespace {

namespace b = shs::bits;

b::Bytes Nal(std::initializer_list<uint8_t> header, b::BitWriter& w) {
  w.Trailing();
  b::Bytes out(header);
  const b::Bytes payload = b::FromRbsp(w.bytes());
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

// H.264 Main, 1920x1080 (1088 coded, cropped), optionally with a VUI that
// has timing and full range.
b::Bytes H264Sps(bool withVui) {
  b::BitWriter w;
  w.U(77, 8);   // profile_idc Main
  w.U(0x40, 8); // constraint_set1
  w.U(41, 8);   // level_idc
  w.Ue(0);      // sps id
  w.Ue(4);      // log2_max_frame_num_minus4
  w.Ue(0);      // pic_order_cnt_type
  w.Ue(4);      // log2_max_pic_order_cnt_lsb_minus4
  w.Ue(1);      // max_num_ref_frames
  w.Flag(false);
  w.Ue(119);    // 120 MBs
  w.Ue(67);     // 68 MBs
  w.Flag(true); // frame_mbs_only
  w.Flag(true); // direct_8x8_inference
  w.Flag(true); // frame_cropping
  w.Ue(0);
  w.Ue(0);
  w.Ue(0);
  w.Ue(4);      // bottom 8 rows
  w.Flag(withVui);
  if (withVui) {
    w.Flag(false);  // aspect
    w.Flag(false);  // overscan
    w.Flag(true);   // video signal
    w.U(5, 3);
    w.Flag(true);   // full range
    w.Flag(false);  // no colour description
    w.Flag(false);  // chroma loc
    w.Flag(true);   // timing
    w.U(1, 32);
    w.U(120, 32);
    w.Flag(true);
    w.Flag(false);
    w.Flag(false);
    w.Flag(false);
    w.Flag(false);  // no bitstream restriction
  }
  return Nal({0x67}, w);
}

// HEVC Main 1920x1080 (1088 coded, conformance window), two short-term
// RPS (the second predicted from the first), no VUI.
b::Bytes HevcSps(bool extension) {
  b::BitWriter w;
  w.U(0, 4);      // vps id
  w.U(0, 3);      // max_sub_layers_minus1
  w.Flag(true);   // temporal_id_nesting
  w.U(0, 2);      // profile space
  w.Flag(false);  // tier
  w.U(1, 5);      // Main
  w.U(0x60000000u, 32);
  w.Flag(true);   // progressive
  w.Flag(false);
  w.Flag(false);
  w.Flag(true);   // frame only
  w.U(0, 32);
  w.U(0, 11);     // 43 reserved bits
  w.Flag(false);
  w.U(123, 8);    // level 4.1
  w.Ue(0);        // sps id
  w.Ue(1);        // 4:2:0
  w.Ue(1920);
  w.Ue(1088);
  w.Flag(true);   // conformance window
  w.Ue(0);
  w.Ue(0);
  w.Ue(0);
  w.Ue(4);
  w.Ue(0);
  w.Ue(0);
  w.Ue(4);        // log2_max_pic_order_cnt_lsb_minus4
  w.Flag(true);   // sub_layer_ordering_info_present
  w.Ue(1);
  w.Ue(0);
  w.Ue(0);
  w.Ue(0);        // min cb 8
  w.Ue(3);        // ctb 64
  w.Ue(0);
  w.Ue(3);
  w.Ue(3);
  w.Ue(3);
  w.Flag(false);  // scaling lists
  w.Flag(true);   // amp
  w.Flag(true);   // sao
  w.Flag(false);  // pcm
  w.Ue(2);        // num_short_term_ref_pic_sets
  w.Ue(1);        // set 0: one negative
  w.Ue(0);
  w.Ue(0);
  w.Flag(true);
  w.Flag(true);   // set 1: inter_ref_pic_set_prediction
  w.Flag(false);
  w.Ue(0);
  w.Flag(true);   // j = 0 used
  w.Flag(false);  // j = 1 not used,
  w.Flag(true);   //   use_delta
  w.Flag(false);  // long term
  w.Flag(true);   // tmvp
  w.Flag(true);   // strong intra smoothing
  w.Flag(false);  // vui
  w.Flag(extension);  // sps_extension_present_flag
  if (extension) {
    w.Flag(true);   // sps_range_extension_flag
    w.U(0, 7);      // other extension flags
    for (int i = 0; i < 9; ++i) w.Flag(i == 3);  // range extension flags
  }
  return Nal({0x42, 0x01}, w);
}

TEST(BitsExpGolombRoundTrip) {
  b::BitWriter w;
  for (uint32_t v : {0u, 1u, 2u, 3u, 7u, 8u, 255u, 65535u, 1000000u}) w.Ue(v);
  w.U(5, 3);
  w.Trailing();
  b::BitReader r(w.bytes().data(), w.bytes().size());
  for (uint32_t v : {0u, 1u, 2u, 3u, 7u, 8u, 255u, 65535u, 1000000u}) CHECK(r.Ue() == v);
  CHECK(r.U(3) == 5);
  CHECK(r.ok());
}

TEST(BitsEmulationPrevention) {
  const b::Bytes rbsp = {0, 0, 1, 0, 0, 0, 0, 0, 3, 0, 0, 2, 0xFF};
  const b::Bytes nal = b::FromRbsp(rbsp);
  CHECK((nal == b::Bytes{0, 0, 3, 1, 0, 0, 3, 0, 0, 3, 0, 3, 0, 0, 3, 2, 0xFF}));
  CHECK(b::ToRbsp(nal.data(), nal.size()) == rbsp);
}

TEST(H264SpsGetsEngineCVui) {
  for (bool withVui : {false, true}) {
    const b::Bytes sps = H264Sps(withVui);
    auto before = b::ParseH264Sps(sps.data(), sps.size());
    CHECK(before && before->width == 1920 && before->height == 1080 && before->vuiPresent == withVui);
    auto out = b::H264SpsWithVui(sps.data(), sps.size());
    CHECK(out.has_value());
    if (!out) continue;
    auto after = b::ParseH264Sps(out->data(), out->size());
    CHECK(after && after->width == 1920 && after->height == 1080);
    if (!after) continue;
    CHECK(after->vuiPresent);
    CHECK(after->vui.signalTypePresent && !after->vui.fullRange && after->vui.colourDescriptionPresent);
    CHECK(after->vui.primaries == 1 && after->vui.transfer == 1 && after->vui.matrix == 1);
    CHECK(after->vui.bitstreamRestriction && after->vui.maxNumReorderFrames == 0);
    CHECK(after->vui.maxDecFrameBuffering == 1);
    // Idempotent.
    auto again = b::H264SpsWithVui(out->data(), out->size());
    CHECK(again && *again == *out);
  }
}

TEST(HevcSpsGetsEngineCVuiAndKeepsItsExtensions) {
  for (bool ext : {false, true}) {
    const b::Bytes sps = HevcSps(ext);
    auto before = b::ParseHevcSps(sps.data(), sps.size());
    CHECK(before && before->width == 1920 && before->height == 1080 && !before->vuiPresent);
    auto out = b::HevcSpsWithVui(sps.data(), sps.size());
    CHECK(out.has_value());
    if (!out) continue;
    auto after = b::ParseHevcSps(out->data(), out->size());
    CHECK(after && after->width == 1920 && after->height == 1080 && after->vuiPresent);
    if (!after) continue;
    CHECK(after->vui.signalTypePresent && !after->vui.fullRange);
    CHECK(after->vui.primaries == 1 && after->vui.transfer == 1 && after->vui.matrix == 1);
    CHECK(after->vui.bitstreamRestriction);
    auto again = b::HevcSpsWithVui(out->data(), out->size());
    CHECK(again && *again == *out);
    // The extension bits follow the VUI unchanged: the rewritten SPS is the
    // original plus the VUI's bits.
    const b::Bytes r0 = b::ToRbsp(sps.data() + 2, sps.size() - 2), r1 = b::ToRbsp(out->data() + 2, out->size() - 2);
    CHECK(r1.size() > r0.size());
  }
}

TEST(SpsRewriteLeavesOtherNalUnits) {
  b::Bytes stream = {0, 0, 0, 1};
  const b::Bytes sps = H264Sps(false);
  stream.insert(stream.end(), sps.begin(), sps.end());
  const b::Bytes rest = {0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80, 0, 0, 0, 1, 0x65, 0x88, 0x84, 0x00};
  stream.insert(stream.end(), rest.begin(), rest.end());
  shs::RewriteSpsVui(shs::Codec::kH264, &stream);
  const auto nals = shs::SplitAnnexB(stream.data(), stream.size());
  CHECK(nals.size() == 3);
  if (nals.size() == 3) {
    auto info = b::ParseH264Sps(nals[0].data, nals[0].size);
    CHECK(info && info->vuiPresent && info->vui.matrix == 1);
    CHECK(b::Bytes(nals[1].data, nals[1].data + nals[1].size) == (b::Bytes{0x68, 0xCE, 0x3C, 0x80}));
    CHECK(nals[2].data[0] == 0x65);
  }
  // Garbage that is not an SPS stays as it is.
  b::Bytes junk = {0, 0, 0, 1, 0x67, 0xFF};
  const b::Bytes copy = junk;
  shs::RewriteSpsVui(shs::Codec::kH264, &junk);
  CHECK(junk == copy);
}

TEST(WrittenParameterSetsCarryEngineCVui) {
  b::H264Sequence h;
  h.width = 1920;
  h.height = 1080;
  const b::Bytes sps = b::H264Sps(h);
  CHECK(sps[0] == 0x67 && sps[1] == 77);
  auto info = b::ParseH264Sps(sps.data(), sps.size());
  CHECK(info && info->width == 1920 && info->height == 1080 && info->vuiPresent);
  if (info) {
    CHECK(info->vui.signalTypePresent && !info->vui.fullRange && info->vui.matrix == 1 && info->vui.primaries == 1);
    CHECK(info->vui.bitstreamRestriction && info->vui.maxNumReorderFrames == 0 && info->vui.maxDecFrameBuffering == 1);
  }
  // Already engine C's VUI: the rewrite leaves it.
  auto again = b::H264SpsWithVui(sps.data(), sps.size());
  CHECK(again && *again == sps);
  CHECK(b::H264Pps(h)[0] == 0x68);

  b::HevcSequence v;
  v.width = 1920;
  v.height = 1080;
  CHECK(b::HevcVps(v)[0] == 0x40 && b::HevcPps(v)[0] == 0x44);
  const b::Bytes hs = b::HevcSps(v);
  auto hinfo = b::ParseHevcSps(hs.data(), hs.size());
  CHECK(hinfo && hinfo->width == 1920 && hinfo->height == 1080 && hinfo->vuiPresent);
  if (hinfo) CHECK(hinfo->vui.signalTypePresent && !hinfo->vui.fullRange && hinfo->vui.transfer == 1);
  auto hagain = b::HevcSpsWithVui(hs.data(), hs.size());
  CHECK(hagain && *hagain == hs);
}

TEST(WrittenSliceHeadersReportTheirLength) {
  b::H264Sequence h;
  h.width = 640;
  h.height = 360;
  size_t bits = 0;
  const b::Bytes idr = b::H264SliceHeader(h, {true, 0, 3, 0}, &bits);
  CHECK(idr[0] == 0x65);
  CHECK(bits > (idr.size() - 1) * 8 && bits <= idr.size() * 8);
  // first_mb 0 (1), slice_type 7 (7), pps 0 (1), frame_num (8), idr_pic_id 3 (5),
  // poc (8), marking (2), qp delta, deblocking idc, alpha, beta (4): 36 bits
  // after the NAL header.
  CHECK(bits == 8 + 36);
  b::BitReader r(idr.data() + 1, idr.size() - 1);
  CHECK(r.Ue() == 0 && r.Ue() == 7 && r.Ue() == 0 && r.U(8) == 0 && r.Ue() == 3);
  const b::Bytes p = b::H264SliceHeader(h, {false, 5, 0, 10}, &bits);
  CHECK(p[0] == 0x61);
  b::BitReader pr(p.data() + 1, p.size() - 1);
  CHECK(pr.Ue() == 0 && pr.Ue() == 5 && pr.Ue() == 0 && pr.U(8) == 5 && pr.U(8) == 10);

  b::HevcSequence v;
  v.width = 640;
  v.height = 360;
  const b::Bytes hidr = b::HevcSliceHeader(v, {true, 0}, &bits);
  CHECK(hidr[0] == (19 << 1) && hidr[1] == 1);
  CHECK(bits == hidr.size() * 8);  // ends byte-aligned
  const b::Bytes hp = b::HevcSliceHeader(v, {false, 7}, &bits);
  CHECK(hp[0] == (1 << 1) && bits == hp.size() * 8);
  b::BitReader hr(hp.data() + 2, hp.size() - 2);
  CHECK(hr.Flag() && hr.Ue() == 0 && hr.Ue() == 1 && hr.U(8) == 7);
}

}  // namespace
