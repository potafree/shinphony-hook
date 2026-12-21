// A PipeWire screen cast stream (docs.pipewire.org: pw_thread_loop,
// pw_stream, SPA video formats and metas) as a FrameSource: BGRx, BGRA,
// RGBx or RGBA, as DMA-BUF (linear, for VA-API) or shared memory; the
// newest buffer is held until the pipeline releases it (no copy), older
// ones go straight back. SPA_META_VideoDamage gives the changed
// rectangles, SPA_META_Cursor the pointer (cursor-only buffers carry no
// picture).
#pragma once

#include <cstdint>
#include <memory>

#include "screen_host/frame_source.h"

namespace shs {

struct PipeWireOptions {
  int fd = -1;          // the portal's PipeWire remote (taken over)
  uint32_t nodeId = 0;  // the screen cast stream
  bool dmabuf = true;   // offer DMA-BUF (linear) before shared memory
  int startTimeoutMs = 5000;
};

std::unique_ptr<FrameSource> MakePipeWireSource(const PipeWireOptions& options);

}  // namespace shs
