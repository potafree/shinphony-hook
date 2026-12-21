#include "screen_host/text_linux.h"

namespace shs {

TextRoute RouteCharacter(std::string_view, const CharLookup&, const HeldKeys&) { return {}; }
UnicodeTier ChooseUnicodeTier(bool, bool, bool) { return UnicodeTier::kDrop; }
std::vector<uint32_t> RunKeysyms(std::string_view) { return {}; }
std::vector<KeyEvent> TypedKeyEvents(const KeyStroke&, const std::vector<uint32_t>&) { return {}; }
std::vector<KeyEvent> PasteKeyEvents(std::optional<KeyStroke>, const std::vector<uint32_t>&) { return {}; }

}  // namespace shs
