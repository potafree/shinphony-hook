// Where a pipeline's pictures come from: the PipeWire stream of a portal
// screen cast, or a synthetic test pattern (tests, bench, headless CI).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "screen_host/cursor_linux.h"
#include "screen_host/picture.h"
#include "screen_host/video_math.h"

namespace shs {

// What changed since the previous Next().
struct FrameInfo {
  int64_t captureMicros = 0;  // NowMicros() when the picture arrived
  bool pictureChanged = false;
  bool damageKnown = false;   // damage lists the changed rectangles
  std::vector<Rect> damage;
  bool cursorUpdated = false;
  bool cursorVisible = false;
  int cursorX = 0, cursorY = 0;  // in picture pixels
  // A new pointer shape (SPA_META_Cursor bitmap), hot spot in its pixels.
  bool cursorShapeUpdated = false;
  CursorBitmap cursorShape;
  int cursorHotX = 0, cursorHotY = 0;
};

class PortalSession;

class FrameSource {
 public:
  virtual ~FrameSource() = default;
  // Starts the stream; width() and height() are known once it returns true.
  virtual bool Start(std::string* error) = 0;
  virtual void Stop() = 0;
  // Waits up to timeoutMs for something new (a picture or the cursor);
  // false on timeout.
  virtual bool Next(int timeoutMs, FrameInfo* info) = 0;
  // The newest picture, valid until Release(); false when none yet. cpu:
  // the caller reads memory (a DMA-BUF is mapped then).
  virtual bool Acquire(Picture* picture, bool cpu) = 0;
  virtual void Release() = 0;
  virtual int width() const = 0;
  virtual int height() const = 0;
  // The stream ended (the portal session was closed, the compositor went).
  virtual bool ended() const { return false; }
  // The pointer is drawn into the picture (the portal had no cursor
  // metadata mode): no Cursor messages, or the client would draw it twice.
  virtual bool cursorEmbedded() const { return false; }
  // The portal session behind the stream (input goes there); none for a
  // synthetic pattern.
  virtual std::shared_ptr<PortalSession> portal() const { return nullptr; }
};

enum class SyntheticAnimation { kNone, kBox, kFull };

// A test pattern at a fixed rate: a static background with text-like
// detail, and a moving box (kBox) or a picture that changes everywhere
// (kFull), with damage rectangles like a compositor's.
std::unique_ptr<FrameSource> MakeSyntheticSource(int width, int height, int fps,
                                                 SyntheticAnimation animation = SyntheticAnimation::kBox);

// Fills a whole BGRx picture with one colour (tests).
void FillBgrx(std::vector<uint8_t>* pixels, int width, int height, uint8_t r, uint8_t g, uint8_t b);

}  // namespace shs
