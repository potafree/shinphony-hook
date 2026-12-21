#include "screen_host/bitstream.h"

#include <algorithm>
#include <cstdlib>

namespace shs::bits {

uint32_t BitReader::U(int bits) {
  uint32_t v = 0;
  for (int i = 0; i < bits; ++i) {
    if (pos_ >= size_ * 8) {
      ok_ = false;
      return 0;
    }
    v = (v << 1) | ((data_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u);
    ++pos_;
  }
  return v;
}

uint32_t BitReader::Ue() {
  int zeros = 0;
  while (ok_ && U(1) == 0) {
    if (++zeros > 31) {
      ok_ = false;
      return 0;
    }
  }
  if (!ok_) return 0;
  if (zeros == 0) return 0;
  return static_cast<uint32_t>((uint64_t{1} << zeros) - 1 + U(zeros));
}

int32_t BitReader::Se() {
  const uint32_t k = Ue();
  return (k & 1) ? static_cast<int32_t>((k + 1) / 2) : -static_cast<int32_t>(k / 2);
}

void BitReader::Skip(size_t bits) {
  if (pos_ + bits > size_ * 8) {
    ok_ = false;
    pos_ = size_ * 8;
    return;
  }
  pos_ += bits;
}

void BitWriter::U(uint32_t value, int bits) {
  for (int i = bits - 1; i >= 0; --i) {
    if (used_ == 8) {
      out_.push_back(0);
      used_ = 0;
    }
    if ((value >> i) & 1u) out_.back() |= static_cast<uint8_t>(0x80u >> used_);
    ++used_;
  }
}

void BitWriter::Ue(uint32_t value) {
  const uint64_t v = uint64_t{value} + 1;
  int len = 0;
  while ((v >> len) > 1) ++len;
  U(0, len);
  for (int i = len; i >= 0; --i) U(static_cast<uint32_t>((v >> i) & 1u), 1);
}

void BitWriter::Copy(const uint8_t* rbsp, size_t from, size_t to) {
  for (size_t p = from; p < to; ++p) U((rbsp[p >> 3] >> (7 - (p & 7))) & 1u, 1);
}

void BitWriter::Trailing() {
  U(1, 1);
  while (used_ != 8) U(0, 1);
}

Bytes ToRbsp(const uint8_t* data, size_t size) {
  Bytes out;
  out.reserve(size);
  int zeros = 0;
  for (size_t i = 0; i < size; ++i) {
    if (zeros >= 2 && data[i] == 3) {
      zeros = 0;
      continue;
    }
    out.push_back(data[i]);
    zeros = data[i] == 0 ? zeros + 1 : 0;
  }
  return out;
}

Bytes FromRbsp(const Bytes& rbsp) {
  Bytes out;
  out.reserve(rbsp.size() + rbsp.size() / 64 + 1);
  int zeros = 0;
  for (uint8_t b : rbsp) {
    if (zeros >= 2 && b <= 3) {
      out.push_back(3);
      zeros = 0;
    }
    out.push_back(b);
    zeros = b == 0 ? zeros + 1 : 0;
  }
  return out;
}

namespace {

// The position of the RBSP stop bit (the last 1 bit); 0 when none.
size_t StopBit(const Bytes& rbsp) {
  for (size_t i = rbsp.size(); i-- > 0;) {
    if (rbsp[i] == 0) continue;
    for (int b = 0; b < 8; ++b) {
      if ((rbsp[i] >> b) & 1u) return i * 8 + static_cast<size_t>(7 - b);
    }
  }
  return 0;
}

void WriteColour(BitWriter& w) {
  w.Flag(true);   // video_signal_type_present_flag
  w.U(5, 3);      // video_format: unspecified
  w.Flag(false);  // video_full_range_flag: limited
  w.Flag(true);   // colour_description_present_flag
  w.U(1, 8);      // colour_primaries: BT.709
  w.U(1, 8);      // transfer_characteristics: BT.709
  w.U(1, 8);      // matrix_coeffs: BT.709
}

void WriteH264Vui(BitWriter& w, uint32_t maxNumRefFrames) {
  w.Flag(false);  // aspect_ratio_info_present_flag
  w.Flag(false);  // overscan_info_present_flag
  WriteColour(w);
  w.Flag(false);  // chroma_loc_info_present_flag
  w.Flag(false);  // timing_info_present_flag
  w.Flag(false);  // nal_hrd_parameters_present_flag
  w.Flag(false);  // vcl_hrd_parameters_present_flag
  w.Flag(false);  // pic_struct_present_flag
  w.Flag(true);   // bitstream_restriction_flag
  w.Flag(true);   // motion_vectors_over_pic_boundaries_flag
  w.Ue(2);        // max_bytes_per_pic_denom
  w.Ue(1);        // max_bits_per_mb_denom
  w.Ue(15);       // log2_max_mv_length_horizontal
  w.Ue(15);       // log2_max_mv_length_vertical
  w.Ue(0);        // max_num_reorder_frames
  w.Ue(std::max<uint32_t>(1, maxNumRefFrames));  // max_dec_frame_buffering
}

void WriteHevcVui(BitWriter& w) {
  w.Flag(false);  // aspect_ratio_info_present_flag
  w.Flag(false);  // overscan_info_present_flag
  WriteColour(w);
  w.Flag(false);  // chroma_loc_info_present_flag
  w.Flag(false);  // neutral_chroma_indication_flag
  w.Flag(false);  // field_seq_flag
  w.Flag(false);  // frame_field_info_present_flag
  w.Flag(false);  // default_display_window_flag
  w.Flag(false);  // vui_timing_info_present_flag
  w.Flag(true);   // bitstream_restriction_flag
  w.Flag(false);  // tiles_fixed_structure_flag
  w.Flag(true);   // motion_vectors_over_pic_boundaries_flag
  w.Flag(true);   // restricted_ref_pic_lists_flag
  w.Ue(0);        // min_spatial_segmentation_idc
  w.Ue(2);        // max_bytes_per_pic_denom
  w.Ue(1);        // max_bits_per_min_cu_denom
  w.Ue(15);       // log2_max_mv_length_horizontal
  w.Ue(15);       // log2_max_mv_length_vertical
}

void ReadColour(BitReader& r, VuiInfo* v) {
  if (r.Flag()) {  // aspect_ratio_info_present_flag
    if (r.U(8) == 255) r.Skip(32);
  }
  if (r.Flag()) r.Skip(1);  // overscan
  v->signalTypePresent = r.Flag();
  if (v->signalTypePresent) {
    v->videoFormat = static_cast<int>(r.U(3));
    v->fullRange = r.Flag();
    v->colourDescriptionPresent = r.Flag();
    if (v->colourDescriptionPresent) {
      v->primaries = static_cast<int>(r.U(8));
      v->transfer = static_cast<int>(r.U(8));
      v->matrix = static_cast<int>(r.U(8));
    }
  }
}

// ---- H.264 ----

void SkipH264Hrd(BitReader& r) {
  const uint32_t cpbCnt = r.Ue() + 1;
  r.Skip(8);  // bit_rate_scale, cpb_size_scale
  for (uint32_t i = 0; i < cpbCnt && r.ok(); ++i) {
    r.Ue();
    r.Ue();
    r.Skip(1);
  }
  r.Skip(20);
}

void ReadH264Vui(BitReader& r, VuiInfo* v) {
  ReadColour(r, v);
  if (r.Flag()) {  // chroma_loc_info_present_flag
    r.Ue();
    r.Ue();
  }
  if (r.Flag()) r.Skip(65);  // timing: num_units_in_tick, time_scale, fixed_frame_rate_flag
  const bool nal = r.Flag();
  if (nal) SkipH264Hrd(r);
  const bool vcl = r.Flag();
  if (vcl) SkipH264Hrd(r);
  if (nal || vcl) r.Skip(1);  // low_delay_hrd_flag
  r.Skip(1);                  // pic_struct_present_flag
  v->bitstreamRestriction = r.Flag();
  if (v->bitstreamRestriction) {
    r.Skip(1);
    r.Ue();
    r.Ue();
    r.Ue();
    r.Ue();
    v->maxNumReorderFrames = static_cast<int>(r.Ue());
    v->maxDecFrameBuffering = static_cast<int>(r.Ue());
  }
}

struct H264Layout {
  SpsInfo info;
  uint32_t maxNumRefFrames = 0;
  size_t vuiFlag = 0;  // bit position of vui_parameters_present_flag in the RBSP
};

std::optional<H264Layout> LayoutH264(const Bytes& rbsp) {
  BitReader r(rbsp.data(), rbsp.size());
  H264Layout out;
  const uint32_t profile = r.U(8);
  r.Skip(16);  // constraint flags, level_idc
  r.Ue();      // seq_parameter_set_id
  uint32_t chroma = 1;
  bool separate = false;
  if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
      profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
      profile == 135) {
    chroma = r.Ue();
    if (chroma == 3) separate = r.Flag();
    r.Ue();      // bit_depth_luma_minus8
    r.Ue();      // bit_depth_chroma_minus8
    r.Skip(1);   // qpprime_y_zero_transform_bypass_flag
    if (r.Flag()) {  // seq_scaling_matrix_present_flag
      const int lists = chroma != 3 ? 8 : 12;
      for (int i = 0; i < lists && r.ok(); ++i) {
        if (!r.Flag()) continue;
        const int n = i < 6 ? 16 : 64;
        int last = 8, next = 8;
        for (int j = 0; j < n && r.ok(); ++j) {
          if (next != 0) next = (last + r.Se() + 256) % 256;
          last = next == 0 ? last : next;
        }
      }
    }
  }
  r.Ue();  // log2_max_frame_num_minus4
  const uint32_t pocType = r.Ue();
  if (pocType == 0) {
    r.Ue();
  } else if (pocType == 1) {
    r.Skip(1);
    r.Se();
    r.Se();
    const uint32_t cycle = r.Ue();
    for (uint32_t i = 0; i < cycle && r.ok(); ++i) r.Se();
  }
  out.maxNumRefFrames = r.Ue();
  r.Skip(1);  // gaps_in_frame_num_value_allowed_flag
  const uint32_t mbW = r.Ue() + 1, mapH = r.Ue() + 1;
  const bool frameMbsOnly = r.Flag();
  if (!frameMbsOnly) r.Skip(1);
  r.Skip(1);  // direct_8x8_inference_flag
  uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
  if (r.Flag()) {
    cl = r.Ue();
    cr = r.Ue();
    ct = r.Ue();
    cb = r.Ue();
  }
  const int arrayType = separate ? 0 : static_cast<int>(chroma);
  const int cropX = arrayType == 0 ? 1 : (arrayType == 3 ? 1 : 2);
  const int cropY = (arrayType == 0 || arrayType == 3 ? 1 : (arrayType == 1 ? 2 : 1)) * (frameMbsOnly ? 1 : 2);
  out.info.width = static_cast<int>(mbW * 16) - cropX * static_cast<int>(cl + cr);
  out.info.height = static_cast<int>(mapH * 16 * (frameMbsOnly ? 1 : 2)) - cropY * static_cast<int>(ct + cb);
  out.vuiFlag = r.pos();
  out.info.vuiPresent = r.Flag();
  if (out.info.vuiPresent) ReadH264Vui(r, &out.info.vui);
  if (!r.ok()) return std::nullopt;
  return out;
}

// ---- HEVC ----

void SkipProfileTierLevel(BitReader& r, uint32_t maxSubLayersMinus1) {
  r.Skip(88);  // general profile space .. general flags
  r.Skip(8);   // general_level_idc
  bool profilePresent[8] = {}, levelPresent[8] = {};
  for (uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
    profilePresent[i] = r.Flag();
    levelPresent[i] = r.Flag();
  }
  if (maxSubLayersMinus1 > 0) {
    for (uint32_t i = maxSubLayersMinus1; i < 8; ++i) r.Skip(2);
  }
  for (uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
    if (profilePresent[i]) r.Skip(88);
    if (levelPresent[i]) r.Skip(8);
  }
}

void SkipScalingListData(BitReader& r) {
  for (int sizeId = 0; sizeId < 4; ++sizeId) {
    for (int matrixId = 0; matrixId < 6; matrixId += sizeId == 3 ? 3 : 1) {
      if (!r.Flag()) {
        r.Ue();  // scaling_list_pred_matrix_id_delta
        continue;
      }
      const int coefNum = std::min(64, 1 << (4 + (sizeId << 1)));
      if (sizeId > 1) r.Se();
      for (int i = 0; i < coefNum && r.ok(); ++i) r.Se();
    }
  }
}

// st_ref_pic_set(idx) in an SPS; numDeltaPocs keeps each set's count.
void SkipStRefPicSet(BitReader& r, uint32_t idx, std::vector<uint32_t>* numDeltaPocs) {
  bool inter = false;
  if (idx != 0) inter = r.Flag();
  if (inter) {
    r.Skip(1);  // delta_rps_sign
    r.Ue();     // abs_delta_rps_minus1
    const uint32_t ref = (*numDeltaPocs)[idx - 1];
    uint32_t count = 0;
    for (uint32_t j = 0; j <= ref && r.ok(); ++j) {
      const bool used = r.Flag();
      bool useDelta = true;
      if (!used) useDelta = r.Flag();
      if (used || useDelta) ++count;
    }
    (*numDeltaPocs)[idx] = count;
    return;
  }
  const uint32_t neg = r.Ue(), pos = r.Ue();
  if (neg > 16 || pos > 16) {
    r.Skip(r.bits());  // out of range: fail
    return;
  }
  for (uint32_t i = 0; i < neg + pos && r.ok(); ++i) {
    r.Ue();
    r.Skip(1);
  }
  (*numDeltaPocs)[idx] = neg + pos;
}

void SkipHevcSubLayerHrd(BitReader& r, uint32_t cpbCnt, bool subPic) {
  for (uint32_t k = 0; k < cpbCnt && r.ok(); ++k) {
    r.Ue();
    r.Ue();
    if (subPic) {
      r.Ue();
      r.Ue();
    }
    r.Skip(1);
  }
}

void SkipHevcHrd(BitReader& r, uint32_t maxSubLayersMinus1) {
  bool nal = r.Flag(), vcl = r.Flag(), subPic = false;
  if (nal || vcl) {
    subPic = r.Flag();
    if (subPic) r.Skip(8 + 5 + 1 + 5);
    r.Skip(8);  // bit_rate_scale, cpb_size_scale
    if (subPic) r.Skip(4);
    r.Skip(15);
  }
  for (uint32_t i = 0; i <= maxSubLayersMinus1 && r.ok(); ++i) {
    const bool general = r.Flag();
    bool withinCvs = true;
    if (!general) withinCvs = r.Flag();
    bool lowDelay = false;
    if (withinCvs) r.Ue();
    else lowDelay = r.Flag();
    uint32_t cpbCnt = 1;
    if (!lowDelay) cpbCnt = r.Ue() + 1;
    if (nal) SkipHevcSubLayerHrd(r, cpbCnt, subPic);
    if (vcl) SkipHevcSubLayerHrd(r, cpbCnt, subPic);
  }
}

void ReadHevcVui(BitReader& r, uint32_t maxSubLayersMinus1, VuiInfo* v) {
  ReadColour(r, v);
  if (r.Flag()) {  // chroma_loc_info_present_flag
    r.Ue();
    r.Ue();
  }
  r.Skip(3);  // neutral_chroma_indication, field_seq, frame_field_info_present
  if (r.Flag()) {  // default_display_window_flag
    for (int i = 0; i < 4; ++i) r.Ue();
  }
  if (r.Flag()) {  // vui_timing_info_present_flag
    r.Skip(64);
    if (r.Flag()) r.Ue();  // poc_proportional_to_timing
    if (r.Flag()) SkipHevcHrd(r, maxSubLayersMinus1);
  }
  v->bitstreamRestriction = r.Flag();
  if (v->bitstreamRestriction) {
    r.Skip(3);
    for (int i = 0; i < 5; ++i) r.Ue();
  }
}

struct HevcLayout {
  SpsInfo info;
  size_t vuiFlag = 0;
  size_t vuiEnd = 0;  // the first bit after the VUI (after the flag when none)
};

std::optional<HevcLayout> LayoutHevc(const Bytes& rbsp) {
  BitReader r(rbsp.data(), rbsp.size());
  HevcLayout out;
  r.Skip(4);  // sps_video_parameter_set_id
  const uint32_t maxSubLayersMinus1 = r.U(3);
  r.Skip(1);  // sps_temporal_id_nesting_flag
  if (maxSubLayersMinus1 > 6) return std::nullopt;
  SkipProfileTierLevel(r, maxSubLayersMinus1);
  r.Ue();  // sps_seq_parameter_set_id
  const uint32_t chroma = r.Ue();
  if (chroma == 3) r.Skip(1);
  const uint32_t w = r.Ue(), h = r.Ue();
  uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
  if (r.Flag()) {
    cl = r.Ue();
    cr = r.Ue();
    ct = r.Ue();
    cb = r.Ue();
  }
  const int subW = (chroma == 1 || chroma == 2) ? 2 : 1, subH = chroma == 1 ? 2 : 1;
  out.info.width = static_cast<int>(w) - subW * static_cast<int>(cl + cr);
  out.info.height = static_cast<int>(h) - subH * static_cast<int>(ct + cb);
  r.Ue();  // bit_depth_luma_minus8
  r.Ue();  // bit_depth_chroma_minus8
  const uint32_t log2MaxPocLsb = r.Ue() + 4;
  const bool orderingAll = r.Flag();
  for (uint32_t i = orderingAll ? 0 : maxSubLayersMinus1; i <= maxSubLayersMinus1 && r.ok(); ++i) {
    r.Ue();
    r.Ue();
    r.Ue();
  }
  for (int i = 0; i < 6; ++i) r.Ue();  // block sizes, transform depths
  if (r.Flag() && r.Flag()) SkipScalingListData(r);  // scaling_list_enabled, sps_scaling_list_data_present
  r.Skip(2);  // amp_enabled_flag, sample_adaptive_offset_enabled_flag
  if (r.Flag()) {  // pcm_enabled_flag
    r.Skip(8);
    r.Ue();
    r.Ue();
    r.Skip(1);
  }
  const uint32_t sets = r.Ue();
  if (sets > 64) return std::nullopt;
  std::vector<uint32_t> numDeltaPocs(sets + 1, 0);
  for (uint32_t i = 0; i < sets && r.ok(); ++i) SkipStRefPicSet(r, i, &numDeltaPocs);
  if (r.Flag()) {  // long_term_ref_pics_present_flag
    const uint32_t n = r.Ue();
    if (n > 32) return std::nullopt;
    for (uint32_t i = 0; i < n && r.ok(); ++i) r.Skip(log2MaxPocLsb + 1);
  }
  r.Skip(2);  // sps_temporal_mvp_enabled_flag, strong_intra_smoothing_enabled_flag
  out.vuiFlag = r.pos();
  out.info.vuiPresent = r.Flag();
  if (out.info.vuiPresent) ReadHevcVui(r, maxSubLayersMinus1, &out.info.vui);
  out.vuiEnd = r.pos();
  if (!r.ok()) return std::nullopt;
  return out;
}

}  // namespace

std::optional<SpsInfo> ParseH264Sps(const uint8_t* nal, size_t size) {
  if (size < 2 || (nal[0] & 0x1F) != 7) return std::nullopt;
  const Bytes rbsp = ToRbsp(nal + 1, size - 1);
  auto layout = LayoutH264(rbsp);
  if (!layout) return std::nullopt;
  return layout->info;
}

std::optional<SpsInfo> ParseHevcSps(const uint8_t* nal, size_t size) {
  if (size < 3 || ((nal[0] >> 1) & 0x3F) != 33) return std::nullopt;
  const Bytes rbsp = ToRbsp(nal + 2, size - 2);
  auto layout = LayoutHevc(rbsp);
  if (!layout) return std::nullopt;
  return layout->info;
}

std::optional<Bytes> H264SpsWithVui(const uint8_t* nal, size_t size) {
  if (size < 2 || (nal[0] & 0x1F) != 7) return std::nullopt;
  const Bytes rbsp = ToRbsp(nal + 1, size - 1);
  auto layout = LayoutH264(rbsp);
  if (!layout) return std::nullopt;
  BitWriter w;
  w.Copy(rbsp.data(), 0, layout->vuiFlag);
  w.Flag(true);  // vui_parameters_present_flag
  WriteH264Vui(w, layout->maxNumRefFrames);
  w.Trailing();
  Bytes out{nal[0]};
  const Bytes payload = FromRbsp(w.bytes());
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

std::optional<Bytes> HevcSpsWithVui(const uint8_t* nal, size_t size) {
  if (size < 3 || ((nal[0] >> 1) & 0x3F) != 33) return std::nullopt;
  const Bytes rbsp = ToRbsp(nal + 2, size - 2);
  auto layout = LayoutHevc(rbsp);
  if (!layout) return std::nullopt;
  const size_t stop = StopBit(rbsp);
  if (stop < layout->vuiEnd) return std::nullopt;
  BitWriter w;
  w.Copy(rbsp.data(), 0, layout->vuiFlag);
  w.Flag(true);  // vui_parameters_present_flag
  WriteHevcVui(w);
  // The SPS extension flags and data as the encoder wrote them.
  w.Copy(rbsp.data(), layout->vuiEnd, stop);
  w.Trailing();
  Bytes out{nal[0], nal[1]};
  const Bytes payload = FromRbsp(w.bytes());
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}


// ---- Writing ----

namespace {

Bytes Finish(std::initializer_list<uint8_t> header, BitWriter& w, bool trailing, size_t* bits) {
  if (trailing) w.Trailing();
  Bytes out(header);
  const Bytes payload = FromRbsp(w.bytes());
  out.insert(out.end(), payload.begin(), payload.end());
  if (bits) {
    // The padding of the last byte is not part of the header.
    const size_t padding = w.bytes().size() * 8 - w.bits();
    *bits = out.size() * 8 - padding;
  }
  return out;
}

void HevcProfileTierLevel(BitWriter& w, int levelIdc) {
  w.U(0, 2);              // general_profile_space
  w.Flag(false);          // general_tier_flag: Main
  w.U(1, 5);              // general_profile_idc: Main
  w.U(0x60000000u, 32);   // compatible with Main and Main 10
  w.Flag(true);           // general_progressive_source_flag
  w.Flag(false);          // general_interlaced_source_flag
  w.Flag(false);          // general_non_packed_constraint_flag
  w.Flag(true);           // general_frame_only_constraint_flag
  w.U(0, 32);             // general_reserved_zero_43bits
  w.U(0, 11);
  w.Flag(false);          // general_inbld_flag
  w.U(static_cast<uint32_t>(levelIdc), 8);
}

}  // namespace

Bytes H264Sps(const H264Sequence& s) {
  BitWriter w;
  const int mbW = (s.width + 15) / 16, mbH = (s.height + 15) / 16;
  w.U(static_cast<uint32_t>(s.profileIdc), 8);
  w.U(s.constraintFlags, 8);
  w.U(static_cast<uint32_t>(s.levelIdc), 8);
  w.Ue(0);  // seq_parameter_set_id
  if (s.profileIdc == 100) {
    w.Ue(1);        // chroma_format_idc 4:2:0
    w.Ue(0);        // bit_depth_luma_minus8
    w.Ue(0);        // bit_depth_chroma_minus8
    w.Flag(false);  // qpprime_y_zero_transform_bypass_flag
    w.Flag(false);  // seq_scaling_matrix_present_flag
  }
  w.Ue(static_cast<uint32_t>(s.log2MaxFrameNum - 4));
  w.Ue(0);  // pic_order_cnt_type
  w.Ue(static_cast<uint32_t>(s.log2MaxPocLsb - 4));
  w.Ue(static_cast<uint32_t>(s.maxNumRefFrames));
  w.Flag(false);  // gaps_in_frame_num_value_allowed_flag
  w.Ue(static_cast<uint32_t>(mbW - 1));
  w.Ue(static_cast<uint32_t>(mbH - 1));
  w.Flag(true);   // frame_mbs_only_flag
  w.Flag(true);   // direct_8x8_inference_flag
  const bool crop = mbW * 16 != s.width || mbH * 16 != s.height;
  w.Flag(crop);
  if (crop) {
    w.Ue(0);
    w.Ue(static_cast<uint32_t>((mbW * 16 - s.width) / 2));
    w.Ue(0);
    w.Ue(static_cast<uint32_t>((mbH * 16 - s.height) / 2));
  }
  w.Flag(true);  // vui_parameters_present_flag
  WriteH264Vui(w, static_cast<uint32_t>(s.maxNumRefFrames));
  return Finish({0x67}, w, true, nullptr);
}

Bytes H264Pps(const H264Sequence& s) {
  BitWriter w;
  w.Ue(0);  // pic_parameter_set_id
  w.Ue(0);  // seq_parameter_set_id
  w.Flag(s.cabac);  // entropy_coding_mode_flag
  w.Flag(false);    // bottom_field_pic_order_in_frame_present_flag
  w.Ue(0);          // num_slice_groups_minus1
  w.Ue(0);          // num_ref_idx_l0_default_active_minus1
  w.Ue(0);          // num_ref_idx_l1_default_active_minus1
  w.Flag(false);    // weighted_pred_flag
  w.U(0, 2);        // weighted_bipred_idc
  w.Ue(static_cast<uint32_t>(2 * std::abs(s.picInitQp - 26) - (s.picInitQp > 26 ? 1 : 0)));  // pic_init_qp_minus26 se
  w.Ue(0);          // pic_init_qs_minus26
  w.Ue(0);          // chroma_qp_index_offset
  w.Flag(true);     // deblocking_filter_control_present_flag
  w.Flag(false);    // constrained_intra_pred_flag
  w.Flag(false);    // redundant_pic_cnt_present_flag
  return Finish({0x68}, w, true, nullptr);
}

Bytes H264SliceHeader(const H264Sequence& s, const H264Slice& sl, size_t* bits) {
  BitWriter w;
  w.Ue(0);                    // first_mb_in_slice
  w.Ue(sl.idr ? 7 : 5);       // slice_type: I / P (all slices of the picture)
  w.Ue(0);                    // pic_parameter_set_id
  w.U(sl.frameNum & ((1u << s.log2MaxFrameNum) - 1), s.log2MaxFrameNum);
  if (sl.idr) w.Ue(sl.idrPicId);
  w.U(sl.pocLsb & ((1u << s.log2MaxPocLsb) - 1), s.log2MaxPocLsb);
  if (!sl.idr) {
    w.Flag(false);  // num_ref_idx_active_override_flag
    w.Flag(false);  // ref_pic_list_modification_flag_l0
  }
  // dec_ref_pic_marking (nal_ref_idc != 0)
  if (sl.idr) {
    w.Flag(false);  // no_output_of_prior_pics_flag
    w.Flag(false);  // long_term_reference_flag
  } else {
    w.Flag(false);  // adaptive_ref_pic_marking_mode_flag
  }
  if (s.cabac && !sl.idr) w.Ue(0);  // cabac_init_idc
  w.Ue(0);  // slice_qp_delta (se 0)
  w.Ue(0);  // disable_deblocking_filter_idc
  w.Ue(0);  // slice_alpha_c0_offset_div2 (se 0)
  w.Ue(0);  // slice_beta_offset_div2 (se 0)
  // nal_ref_idc 3; IDR (5) or non-IDR (1) slice.
  return Finish({static_cast<uint8_t>(sl.idr ? 0x65 : 0x61)}, w, false, bits);
}

Bytes HevcVps(const HevcSequence& s) {
  BitWriter w;
  w.U(0, 4);       // vps_video_parameter_set_id
  w.Flag(true);    // vps_base_layer_internal_flag
  w.Flag(true);    // vps_base_layer_available_flag
  w.U(0, 6);       // vps_max_layers_minus1
  w.U(0, 3);       // vps_max_sub_layers_minus1
  w.Flag(true);    // vps_temporal_id_nesting_flag
  w.U(0xFFFF, 16); // vps_reserved_0xffff_16bits
  HevcProfileTierLevel(w, s.levelIdc);
  w.Flag(true);    // vps_sub_layer_ordering_info_present_flag
  w.Ue(1);         // vps_max_dec_pic_buffering_minus1: the picture and its reference
  w.Ue(0);         // vps_max_num_reorder_pics
  w.Ue(0);         // vps_max_latency_increase_plus1
  w.U(0, 6);       // vps_max_layer_id
  w.Ue(0);         // vps_num_layer_sets_minus1
  w.Flag(false);   // vps_timing_info_present_flag
  w.Flag(false);   // vps_extension_flag
  return Finish({0x40, 0x01}, w, true, nullptr);
}

Bytes HevcSps(const HevcSequence& s) {
  BitWriter w;
  w.U(0, 4);     // sps_video_parameter_set_id
  w.U(0, 3);     // sps_max_sub_layers_minus1
  w.Flag(true);  // sps_temporal_id_nesting_flag
  HevcProfileTierLevel(w, s.levelIdc);
  w.Ue(0);       // sps_seq_parameter_set_id
  w.Ue(1);       // chroma_format_idc 4:2:0
  w.Ue(static_cast<uint32_t>(s.width));
  w.Ue(static_cast<uint32_t>(s.height));
  w.Flag(false);  // conformance_window_flag
  w.Ue(0);        // bit_depth_luma_minus8
  w.Ue(0);        // bit_depth_chroma_minus8
  w.Ue(static_cast<uint32_t>(s.log2MaxPocLsb - 4));
  w.Flag(true);   // sps_sub_layer_ordering_info_present_flag
  w.Ue(1);        // sps_max_dec_pic_buffering_minus1
  w.Ue(0);        // sps_max_num_reorder_pics
  w.Ue(0);        // sps_max_latency_increase_plus1
  w.Ue(static_cast<uint32_t>(s.log2MinCbMinus3));
  w.Ue(static_cast<uint32_t>(s.log2DiffMaxMinCb));
  w.Ue(static_cast<uint32_t>(s.log2MinTbMinus2));
  w.Ue(static_cast<uint32_t>(s.log2DiffMaxMinTb));
  w.Ue(static_cast<uint32_t>(s.maxTransformDepthInter));
  w.Ue(static_cast<uint32_t>(s.maxTransformDepthIntra));
  w.Flag(false);  // scaling_list_enabled_flag
  w.Flag(s.amp);
  w.Flag(s.sao);
  w.Flag(false);  // pcm_enabled_flag
  w.Ue(0);        // num_short_term_ref_pic_sets: each P slice carries its own
  w.Flag(false);  // long_term_ref_pics_present_flag
  w.Flag(s.temporalMvp);
  w.Flag(s.strongIntra);
  w.Flag(true);   // vui_parameters_present_flag
  WriteHevcVui(w);
  w.Flag(false);  // sps_extension_present_flag
  return Finish({0x42, 0x01}, w, true, nullptr);
}

Bytes HevcPps(const HevcSequence& s) {
  BitWriter w;
  w.Ue(0);        // pps_pic_parameter_set_id
  w.Ue(0);        // pps_seq_parameter_set_id
  w.Flag(false);  // dependent_slice_segments_enabled_flag
  w.Flag(false);  // output_flag_present_flag
  w.U(0, 3);      // num_extra_slice_header_bits
  w.Flag(false);  // sign_data_hiding_enabled_flag
  w.Flag(false);  // cabac_init_present_flag
  w.Ue(0);        // num_ref_idx_l0_default_active_minus1
  w.Ue(0);        // num_ref_idx_l1_default_active_minus1
  w.Ue(static_cast<uint32_t>(2 * std::abs(s.initQp - 26) - (s.initQp > 26 ? 1 : 0)));  // init_qp_minus26 se
  w.Flag(false);  // constrained_intra_pred_flag
  w.Flag(false);  // transform_skip_enabled_flag
  w.Flag(s.cuQpDelta);
  if (s.cuQpDelta) w.Ue(0);  // diff_cu_qp_delta_depth
  w.Ue(0);        // pps_cb_qp_offset
  w.Ue(0);        // pps_cr_qp_offset
  w.Flag(false);  // pps_slice_chroma_qp_offsets_present_flag
  w.Flag(false);  // weighted_pred_flag
  w.Flag(false);  // weighted_bipred_flag
  w.Flag(false);  // transquant_bypass_enabled_flag
  w.Flag(false);  // tiles_enabled_flag
  w.Flag(false);  // entropy_coding_sync_enabled_flag
  w.Flag(true);   // pps_loop_filter_across_slices_enabled_flag
  w.Flag(false);  // deblocking_filter_control_present_flag
  w.Flag(false);  // pps_scaling_list_data_present_flag
  w.Flag(false);  // lists_modification_present_flag
  w.Ue(0);        // log2_parallel_merge_level_minus2
  w.Flag(false);  // slice_segment_header_extension_present_flag
  w.Flag(false);  // pps_extension_present_flag
  return Finish({0x44, 0x01}, w, true, nullptr);
}

Bytes HevcSliceHeader(const HevcSequence& s, const HevcSlice& sl, size_t* bits) {
  BitWriter w;
  w.Flag(true);  // first_slice_segment_in_pic_flag
  if (sl.idr) w.Flag(false);  // no_output_of_prior_pics_flag
  w.Ue(0);       // slice_pic_parameter_set_id
  w.Ue(sl.idr ? 2 : 1);  // slice_type: I / P
  bool tmvp = false;
  if (!sl.idr) {
    w.U(sl.poc & ((1u << s.log2MaxPocLsb) - 1), s.log2MaxPocLsb);
    w.Flag(false);  // short_term_ref_pic_set_sps_flag
    // st_ref_pic_set(0): the previous picture, used.
    w.Ue(1);        // num_negative_pics
    w.Ue(0);        // num_positive_pics
    w.Ue(0);        // delta_poc_s0_minus1
    w.Flag(true);   // used_by_curr_pic_s0_flag
    if (s.temporalMvp) {
      tmvp = true;
      w.Flag(true);  // slice_temporal_mvp_enabled_flag
    }
  }
  if (s.sao) {
    w.Flag(true);  // slice_sao_luma_flag
    w.Flag(true);  // slice_sao_chroma_flag
  }
  if (!sl.idr) {
    w.Flag(false);  // num_ref_idx_active_override_flag
    (void)tmvp;     // P: collocated_from_l0 inferred, one reference: no collocated_ref_idx
    w.Ue(0);        // five_minus_max_num_merge_cand
  }
  w.Ue(0);  // slice_qp_delta (se 0)
  // pps_loop_filter_across_slices_enabled_flag, deblocking on:
  w.Flag(true);  // slice_loop_filter_across_slices_enabled_flag
  w.Align();     // byte_alignment()
  const uint8_t type = sl.idr ? 19 : 1;  // IDR_W_RADL : TRAIL_R
  return Finish({static_cast<uint8_t>(type << 1), 0x01}, w, false, bits);
}

}  // namespace shs::bits
