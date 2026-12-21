// Not written yet: no encoder, SPS left as they are.
#include "screen_host/encoder.h"

namespace shs {

std::vector<std::string> RenderNodes() { return {}; }
void RewriteSpsVui(Codec, std::vector<uint8_t>*) {}
std::unique_ptr<VideoEncoder> MakeEncoder(EncoderKind, const EncoderConfig&, std::string*) { return nullptr; }

}  // namespace shs
