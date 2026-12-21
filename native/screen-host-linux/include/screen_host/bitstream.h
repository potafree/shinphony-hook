// H.264 and HEVC headers (ITU-T H.264 7.3 and Annex E, ITU-T H.265 7.3 and
// Annex E): parameter sets and slice headers as the VA-API encoder hands
// them to the driver (packed headers), reading an SPS back, and putting
// engine C's VUI into an encoder's own SPS when the driver writes the
// headers itself.
//
// Engine C's VUI: BT.709 primaries, transfer and matrix, limited range, and
// a bitstream restriction with no reordering (no B-frames, so Apple's
// decoder outputs each frame at once).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace shs::bits {

using Bytes = std::vector<uint8_t>;

class BitReader {
 public:
  BitReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
  uint32_t U(int bits);
  bool Flag() { return U(1) != 0; }
  uint32_t Ue();
  int32_t Se();
  void Skip(size_t bits);
  size_t pos() const { return pos_; }
  size_t bits() const { return size_ * 8; }
  bool ok() const { return ok_; }

 private:
  const uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
  bool ok_ = true;
};

class BitWriter {
 public:
  void U(uint32_t value, int bits);
  void Flag(bool v) { U(v ? 1 : 0, 1); }
  void Ue(uint32_t value);
  // Copies bits [from, to) of an RBSP.
  void Copy(const uint8_t* rbsp, size_t from, size_t to);
  // rbsp_trailing_bits: the stop bit, then zeros to the byte.
  void Trailing();
  // byte_alignment() (HEVC): a one bit, then zeros to the byte.
  void Align() { Trailing(); }
  const Bytes& bytes() const { return out_; }
  size_t bits() const { return out_.size() * 8 - static_cast<size_t>(8 - used_); }

 private:
  Bytes out_;
  int used_ = 8;  // bits used in the last byte
};

// NAL payload <-> RBSP (emulation prevention bytes).
Bytes ToRbsp(const uint8_t* data, size_t size);
Bytes FromRbsp(const Bytes& rbsp);

struct VuiInfo {
  bool signalTypePresent = false;
  int videoFormat = 5;
  bool fullRange = false;
  bool colourDescriptionPresent = false;
  int primaries = 2, transfer = 2, matrix = 2;  // 2: unspecified
  bool bitstreamRestriction = false;
  int maxNumReorderFrames = -1;  // H.264 VUI only
  int maxDecFrameBuffering = -1;
};

struct SpsInfo {
  int width = 0, height = 0;  // after cropping (conformance window)
  bool vuiPresent = false;
  VuiInfo vui;
};

// SPS NAL units (with their NAL header, without a start code).
std::optional<SpsInfo> ParseH264Sps(const uint8_t* nal, size_t size);
std::optional<SpsInfo> ParseHevcSps(const uint8_t* nal, size_t size);

// The same SPS with engine C's VUI (BT.709, limited range, no reordering)
// in place of the encoder's; nullopt when it cannot be parsed (left as it
// is by the caller).
std::optional<Bytes> H264SpsWithVui(const uint8_t* nal, size_t size);
std::optional<Bytes> HevcSpsWithVui(const uint8_t* nal, size_t size);

// ---- Writing (one slice per picture, IDR and P pictures, one reference) ----

// The NAL units below carry their NAL header and emulation prevention
// bytes, without a start code. Slice headers stop where the slice data
// starts; *bits is their exact length (H.264 CABAC aligns in the slice
// data; HEVC's header ends byte-aligned).

struct H264Sequence {
  int profileIdc = 77;           // Main
  uint8_t constraintFlags = 0x40;  // constraint_set1 (Main)
  int levelIdc = 41;
  int width = 0, height = 0;     // the picture; coded in 16x16 macroblocks, cropped
  int log2MaxFrameNum = 8, log2MaxPocLsb = 8;
  int maxNumRefFrames = 1;
  bool cabac = true;
  int picInitQp = 26;
};
Bytes H264Sps(const H264Sequence& s);
Bytes H264Pps(const H264Sequence& s);
struct H264Slice {
  bool idr = false;
  uint32_t frameNum = 0, idrPicId = 0, pocLsb = 0;
};
Bytes H264SliceHeader(const H264Sequence& s, const H264Slice& slice, size_t* bits);

struct HevcSequence {
  int levelIdc = 123;           // 30 x level
  int width = 0, height = 0;    // multiples of the smallest coding block
  int log2MinCbMinus3 = 0, log2DiffMaxMinCb = 2;
  int log2MinTbMinus2 = 0, log2DiffMaxMinTb = 3;
  int maxTransformDepthInter = 3, maxTransformDepthIntra = 3;
  bool amp = true, sao = false, temporalMvp = false, strongIntra = false, cuQpDelta = true;
  int log2MaxPocLsb = 8;
  int initQp = 26;
};
Bytes HevcVps(const HevcSequence& s);
Bytes HevcSps(const HevcSequence& s);
Bytes HevcPps(const HevcSequence& s);
struct HevcSlice {
  bool idr = false;
  uint32_t poc = 0;  // since the IDR
};
Bytes HevcSliceHeader(const HevcSequence& s, const HevcSlice& slice, size_t* bits);

}  // namespace shs::bits
