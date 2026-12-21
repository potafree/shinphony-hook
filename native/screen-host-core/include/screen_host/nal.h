// Annex B (start-code) bitstreams from Media Foundation encoders, turned into
// the engine C wire layout: parameter sets apart (VideoFormat 0x82) and the
// remaining NAL units each prefixed with a big-endian u32 length (VideoFrame
// 0x83).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace shs {

enum class Codec : uint8_t { kHevc = 1, kH264 = 2 };
// What the host asks the encoder for: HEVC when available (auto), or one.
enum class CodecPreference { kAuto, kHevc, kH264 };

struct NalView {
  const uint8_t* data;
  size_t size;
};

// NAL units between start codes (00 00 01 or 00 00 00 01). Zero bytes that
// trail a NAL before the next start code are not part of it.
std::vector<NalView> SplitAnnexB(const uint8_t* data, size_t size);

struct PackedAccessUnit {
  // HEVC: VPS, SPS, PPS; H.264: SPS, PPS; in stream order, without start codes.
  std::vector<std::vector<uint8_t>> parameterSets;
  // Every other NAL except access unit delimiters, length-prefixed.
  std::vector<uint8_t> sample;
  // An IDR/IRAP picture is in the access unit.
  bool keyframe = false;
};

PackedAccessUnit PackAccessUnit(Codec codec, const uint8_t* data, size_t size);

}  // namespace shs
