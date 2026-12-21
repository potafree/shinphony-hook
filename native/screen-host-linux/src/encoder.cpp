#include "screen_host/encoder.h"

#include <sys/stat.h>

#include "screen_host/bitstream.h"

namespace shs {

std::vector<std::string> RenderNodes() {
  std::vector<std::string> out;
  for (int i = 128; i <= 135; ++i) {
    const std::string path = "/dev/dri/renderD" + std::to_string(i);
    struct stat st{};
    if (stat(path.c_str(), &st) == 0 && S_ISCHR(st.st_mode)) out.push_back(path);
  }
  return out;
}

void RewriteSpsVui(Codec codec, std::vector<uint8_t>* annexB) {
  const std::vector<NalView> nals = SplitAnnexB(annexB->data(), annexB->size());
  std::vector<uint8_t> out;
  out.reserve(annexB->size() + 64);
  bool changed = false;
  for (const NalView& n : nals) {
    out.insert(out.end(), {0, 0, 0, 1});
    std::optional<bits::Bytes> sps;
    if (codec == Codec::kH264 && n.size >= 1 && (n.data[0] & 0x1F) == 7) sps = bits::H264SpsWithVui(n.data, n.size);
    if (codec == Codec::kHevc && n.size >= 2 && ((n.data[0] >> 1) & 0x3F) == 33) sps = bits::HevcSpsWithVui(n.data, n.size);
    if (sps) {
      out.insert(out.end(), sps->begin(), sps->end());
      changed = true;
    } else {
      out.insert(out.end(), n.data, n.data + n.size);
    }
  }
  if (changed) annexB->swap(out);
}

std::unique_ptr<VideoEncoder> MakeEncoder(EncoderKind kind, const EncoderConfig& config, std::string* log) {
  std::string why;
  if (kind != EncoderKind::kOpenH264) {
    auto va = MakeVaapiEncoder();
    if (va && va->Init(config, &why)) return va;
    if (log) *log += "vaapi: " + why + "; ";
    if (kind == EncoderKind::kVaapi) return nullptr;
  }
  if (config.codec == CodecPreference::kHevc) {
    if (log) *log += "openh264: no HEVC; ";
    return nullptr;
  }
  auto sw = MakeOpenH264Encoder();
  why.clear();
  if (sw && sw->Init(config, &why)) return sw;
  if (log) *log += "openh264: " + why + "; ";
  return nullptr;
}

}  // namespace shs
