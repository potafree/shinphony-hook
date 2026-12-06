#include "screen_host/typist.h"

#include "screen_host/input_map.h"

namespace shs {

Typist::Typist(Ports ports) : ports_(std::move(ports)) {}

// Red stub: types everything at once without waiting (the old behaviour).
void Typist::Type(std::string_view utf8) {
  for (const TextPiece& piece : SplitText(utf8)) {
    if (piece.isReturn) {
      ports_.returnKey();
      continue;
    }
    for (char16_t u : piece.units) {
      ports_.unicode(u, true);
      ports_.unicode(u, false);
    }
  }
}

bool Typist::Done() { return true; }

void Typist::Release() {}

}  // namespace shs
