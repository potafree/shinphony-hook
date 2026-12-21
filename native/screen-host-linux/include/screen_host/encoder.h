// A video encoder for the Linux host: converts a captured picture (crop,
// scale, BT.709 limited range) and encodes it synchronously into one Annex B
// access unit. No B-frames; keyframes on request; refine re-encodes the last
// converted picture as a sharp keyframe (QP at most 24, the rate limit
// lifted for that frame).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "screen_host/nal.h"
#include "screen_host/picture.h"
#include "screen_host/video_math.h"

namespace shs {

enum class EncoderKind { kAuto, kVaapi, kOpenH264 };

struct EncoderConfig {
  CodecPreference codec = CodecPreference::kAuto;
  int sourceWidth = 0, sourceHeight = 0;  // the captured picture
  Rect crop;                              // part of it to encode; empty = all
  int width = 0, height = 0;              // the encoded size (even)
  int fps = 30;
  uint32_t bitsPerSecond = 6'000'000;     // target; the peak is 1.5x
  int keyframeSeconds = 4;
  std::string renderNode;                 // VA-API: empty = scan renderD128..135
};

constexpr int kRefineMaxQp = 24;

struct EncodedPicture {
  std::vector<uint8_t> annexB;
  bool keyframe = false;
};

class VideoEncoder {
 public:
  virtual ~VideoEncoder() = default;
  virtual bool Init(const EncoderConfig& config, std::string* error) = 0;
  // false: the picture could not be converted or encoded (out is empty).
  virtual bool Encode(const Picture& picture, bool keyframe, EncodedPicture* out) = 0;
  virtual bool EncodeRefine(EncodedPicture* out) = 0;
  virtual void SetBitrate(uint32_t bitsPerSecond) = 0;
  virtual Codec codec() const = 0;
  virtual std::string name() const = 0;
  // The encoded size: the configured one, or smaller to the encoder's
  // alignment (VA-API HEVC: a multiple of 8, its smallest coding block).
  virtual int width() const = 0;
  virtual int height() const = 0;
  // Takes DMA-BUF pictures (else they must be in memory).
  virtual bool dmabuf() const { return false; }
};

std::unique_ptr<VideoEncoder> MakeOpenH264Encoder();
std::unique_ptr<VideoEncoder> MakeVaapiEncoder();

// The first that initializes: VA-API (HEVC, else H.264), then OpenH264
// (H.264) unless the kind or the codec rules one out. log collects why the
// others did not.
std::unique_ptr<VideoEncoder> MakeEncoder(EncoderKind kind, const EncoderConfig& config, std::string* log);

// The parameter sets of an Annex B access unit with engine C's VUI in each
// SPS (bitstream.h); other NAL units unchanged.
void RewriteSpsVui(Codec codec, std::vector<uint8_t>* annexB);

// The VA-API render nodes present (/dev/dri/renderD128..135).
std::vector<std::string> RenderNodes();

}  // namespace shs
