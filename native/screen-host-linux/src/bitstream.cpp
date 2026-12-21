// Not written yet: nothing is read or written.
#include "screen_host/bitstream.h"

namespace shs::bits {

uint32_t BitReader::U(int) {
  ok_ = false;
  return 0;
}
uint32_t BitReader::Ue() {
  ok_ = false;
  return 0;
}
int32_t BitReader::Se() {
  ok_ = false;
  return 0;
}
void BitReader::Skip(size_t) { ok_ = false; }
void BitWriter::U(uint32_t, int) {}
void BitWriter::Ue(uint32_t) {}
void BitWriter::Copy(const uint8_t*, size_t, size_t) {}
void BitWriter::Trailing() {}
Bytes ToRbsp(const uint8_t*, size_t) { return {}; }
Bytes FromRbsp(const Bytes&) { return {}; }
std::optional<SpsInfo> ParseH264Sps(const uint8_t*, size_t) { return std::nullopt; }
std::optional<SpsInfo> ParseHevcSps(const uint8_t*, size_t) { return std::nullopt; }
std::optional<Bytes> H264SpsWithVui(const uint8_t*, size_t) { return std::nullopt; }
std::optional<Bytes> HevcSpsWithVui(const uint8_t*, size_t) { return std::nullopt; }
Bytes H264Sps(const H264Sequence&) { return {}; }
Bytes H264Pps(const H264Sequence&) { return {}; }
Bytes H264SliceHeader(const H264Sequence&, const H264Slice&, size_t* bits) {
  if (bits) *bits = 0;
  return {};
}
Bytes HevcVps(const HevcSequence&) { return {}; }
Bytes HevcSps(const HevcSequence&) { return {}; }
Bytes HevcPps(const HevcSequence&) { return {}; }
Bytes HevcSliceHeader(const HevcSequence&, const HevcSlice&, size_t* bits) {
  if (bits) *bits = 0;
  return {};
}

}  // namespace shs::bits
