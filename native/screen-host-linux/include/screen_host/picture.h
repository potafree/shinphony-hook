// A captured picture as the encoders take it: 32-bit RGB in memory (MemFd /
// synthetic) or a DMA-BUF (PipeWire's zero-copy buffers).
#pragma once

#include <cstdint>

namespace shs {

// Byte order in memory (SPA_VIDEO_FORMAT_* names); X is ignored.
enum class PixelFormat : uint8_t {
  kBGRx,  // DRM XRGB8888
  kBGRA,  // DRM ARGB8888
  kRGBx,  // DRM XBGR8888
  kRGBA,  // DRM ABGR8888
};

struct Picture {
  int width = 0, height = 0;
  PixelFormat format = PixelFormat::kBGRx;
  int stride = 0;  // bytes per row (both kinds)
  // CPU memory, or nullptr for a DMA-BUF.
  const uint8_t* data = nullptr;
  // DMA-BUF (data == nullptr): one plane.
  int dmabufFd = -1;
  uint32_t offset = 0;
  uint64_t modifier = 0;  // DRM format modifier (0: linear)
};

}  // namespace shs
