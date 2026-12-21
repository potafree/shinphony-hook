// What the server needs per session from the platform (no Winsock headers).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "screen_host/session.h"

namespace shs {

// What a session needs from the platform; made per session.
struct SessionDeps {
  std::unique_ptr<VideoPipeline> video;
  std::unique_ptr<InputSink> input;
};

// Events the video pipeline reports; the runner forwards them to the strand.
struct PipelineEvents {
  std::function<bool(int64_t captureMicros)> admit;
  std::function<void(EncodedUnit)> frame;
  std::function<void(double changedShare)> picture;
  std::function<void(int x, int y, bool visible)> cursor;
  std::function<void(int hotX, int hotY, int w, int h, std::vector<uint8_t> png)> cursorImage;
  std::function<void(DesktopState)> desktop;
  std::function<void(bool blocked)> inputBlocked;
  // The host's clipboard has new text (from another app): Clipboard 0x84.
  std::function<void(std::string utf8)> clipboard;
};

// Makes a session's pipeline and input; it gets the events the pipeline
// reports into.
using SessionDepsFactory = std::function<SessionDeps(const PipelineEvents&)>;

}  // namespace shs
