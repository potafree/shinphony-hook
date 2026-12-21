#include "screen_host/nal.h"

namespace shs {

namespace {

// Offset of the first byte after the next start code at or after pos, and
// the offset where that start code begins; size when there is none.
bool NextStartCode(const uint8_t* d, size_t size, size_t pos, size_t* codeAt,
                   size_t* payloadAt) {
  for (size_t i = pos; i + 2 < size; ++i) {
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
      *codeAt = i;
      *payloadAt = i + 3;
      return true;
    }
  }
  return false;
}

void AppendLengthPrefixed(std::vector<uint8_t>& out, const NalView& nal) {
  const uint32_t n = static_cast<uint32_t>(nal.size);
  out.push_back(static_cast<uint8_t>(n >> 24));
  out.push_back(static_cast<uint8_t>(n >> 16));
  out.push_back(static_cast<uint8_t>(n >> 8));
  out.push_back(static_cast<uint8_t>(n));
  out.insert(out.end(), nal.data, nal.data + nal.size);
}

}  // namespace

std::vector<NalView> SplitAnnexB(const uint8_t* data, size_t size) {
  std::vector<NalView> nals;
  size_t codeAt = 0, start = 0;
  if (!data || !NextStartCode(data, size, 0, &codeAt, &start)) return nals;
  while (start <= size) {
    size_t nextCode = size, nextStart = size;
    const bool more = NextStartCode(data, size, start, &nextCode, &nextStart);
    size_t end = more ? nextCode : size;
    while (end > start && data[end - 1] == 0) --end;  // trailing zeros / 4-byte code
    if (end > start) nals.push_back({data + start, end - start});
    if (!more) break;
    start = nextStart;
  }
  return nals;
}

PackedAccessUnit PackAccessUnit(Codec codec, const uint8_t* data, size_t size) {
  PackedAccessUnit out;
  for (const NalView& nal : SplitAnnexB(data, size)) {
    if (codec == Codec::kHevc) {
      if (nal.size < 2) continue;
      const int type = (nal.data[0] >> 1) & 0x3F;
      if (type == 35) continue;  // AUD
      if (type >= 32 && type <= 34) {  // VPS, SPS, PPS
        out.parameterSets.emplace_back(nal.data, nal.data + nal.size);
        continue;
      }
      if (type >= 16 && type <= 23) out.keyframe = true;  // IRAP
    } else {
      const int type = nal.data[0] & 0x1F;
      if (type == 9) continue;  // AUD
      if (type == 7 || type == 8) {  // SPS, PPS
        out.parameterSets.emplace_back(nal.data, nal.data + nal.size);
        continue;
      }
      if (type == 5) out.keyframe = true;  // IDR
    }
    AppendLengthPrefixed(out.sample, nal);
  }
  return out;
}

}  // namespace shs
