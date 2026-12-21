#include "screen_host/cursor_linux.h"

namespace shs {

CursorBitmap CursorFromSpa(uint32_t, int, int, int, const uint8_t*, size_t) { return {}; }
CursorPlan PlanCursor(int, int, int, int, int, int, int, int) { return {}; }
CursorBitmap ScaleCursor(const CursorBitmap&, int, int) { return {}; }
std::vector<uint8_t> EncodePng(const CursorBitmap&) { return {}; }
std::optional<CursorImages::Image> CursorImages::Update(const CursorBitmap&, int, int, int, int, int, int) {
  return std::nullopt;
}

}  // namespace shs
