// Committed text routing on Linux (text_linux.h): keymap keys first, then the
// clipboard paste, then keysyms, and the key events around a typed key.
#include <optional>
#include <string>

#include "check.h"
#include "screen_host/keymap_linux.h"
#include "screen_host/text_linux.h"

namespace {

using shs::HeldKeys;
using shs::KeyEvent;
using shs::KeyStroke;
using shs::TextRoute;

shs::CharLookup Us() {
  static std::unique_ptr<shs::XkbKeymap> km = shs::XkbKeymap::FromNames("us");
  return [](uint32_t cp) -> std::optional<KeyStroke> { return km ? km->LookupChar(cp) : std::nullopt; };
}

bool IsKey(const TextRoute& r, uint32_t evdev, bool shift) {
  return r.kind == TextRoute::kKey && r.key.evdev == evdev && r.key.shift == shift;
}

}  // namespace

TEST(TextRoutesKeymapCharactersAsKeys) {
  const HeldKeys none;
  CHECK(IsKey(shs::RouteCharacter("a", Us(), none), 30, false));
  CHECK(IsKey(shs::RouteCharacter("A", Us(), none), 30, true));
  CHECK(IsKey(shs::RouteCharacter("@", Us(), none), 3, true));  // Shift+2
  CHECK(IsKey(shs::RouteCharacter(" ", Us(), none), 57, false));
  // Line breaks are Return.
  CHECK(IsKey(shs::RouteCharacter("\n", Us(), none), shs::kEvdevEnter, false));
  CHECK(IsKey(shs::RouteCharacter("\r", Us(), none), shs::kEvdevEnter, false));
  CHECK(IsKey(shs::RouteCharacter("\r\n", Us(), none), shs::kEvdevEnter, false));
  // Other control characters are nothing.
  CHECK(shs::RouteCharacter("\x07", Us(), none).kind == TextRoute::kNothing);
  CHECK(shs::RouteCharacter("", Us(), none).kind == TextRoute::kNothing);
}

TEST(TextRoutesWhatTheKeymapCannotTypeAsUnicode) {
  const HeldKeys none;
  for (const char* s : {"\xC3\xB1", "\xC3\xA9", "\xE4\xBD\xA0", "\xF0\x9F\x91\x8B", "\xF0\x9F\x8F\xBD",
                        "\xE2\x80\x8D", "\xE2\x80\x94"}) {  // ñ é 你 👋 🏽 ZWJ —
    const TextRoute r = shs::RouteCharacter(s, Us(), none);
    CHECK(r.kind == TextRoute::kUnicode && r.utf8 == s);
  }
  // No keymap at all: everything printable is Unicode.
  CHECK(shs::RouteCharacter("a", nullptr, none).kind == TextRoute::kUnicode);
}

TEST(TextHeldModifiersAndCapsLock) {
  HeldKeys ctrl;
  ctrl.other = true;
  CHECK(shs::RouteCharacter("a", Us(), ctrl).kind == TextRoute::kUnicode);  // never a shortcut
  HeldKeys caps;
  caps.capsLock = true;
  CHECK(IsKey(shs::RouteCharacter("a", Us(), caps), 30, true));   // Caps Lock types A unshifted: Shift for a
  CHECK(IsKey(shs::RouteCharacter("A", Us(), caps), 30, false));
  CHECK(IsKey(shs::RouteCharacter("1", Us(), caps), 2, false));   // digits are not touched
  HeldKeys shift;
  shift.shift = true;
  CHECK(IsKey(shs::RouteCharacter("a", Us(), shift), 30, false));  // the events release it (below)
}

TEST(TextUnicodeTiers) {
  using T = shs::UnicodeTier;
  CHECK(shs::ChooseUnicodeTier(/*clipboard=*/true, /*keysyms=*/true, /*otherHeld=*/false) == T::kPaste);
  CHECK(shs::ChooseUnicodeTier(true, false, false) == T::kPaste);
  CHECK(shs::ChooseUnicodeTier(false, true, false) == T::kKeysym);
  CHECK(shs::ChooseUnicodeTier(false, false, false) == T::kDrop);
  CHECK(shs::ChooseUnicodeTier(true, true, true) == T::kKeysym);  // Ctrl held: no Ctrl+V
  CHECK(shs::ChooseUnicodeTier(true, false, true) == T::kPaste);
  CHECK(shs::ChooseUnicodeTier(false, false, true) == T::kDrop);
}

TEST(TextRunKeysymsKeepEveryCodePointOfAZwjSequence) {
  // 👨‍👩‍👧: man, ZWJ, woman, ZWJ, girl.
  const std::string family = "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7";
  const std::vector<uint32_t> k = shs::RunKeysyms(family);
  CHECK((k == std::vector<uint32_t>{0x0101F468, 0x0100200D, 0x0101F469, 0x0100200D, 0x0101F467}));
  CHECK((shs::RunKeysyms("\xC3\xB1\xE4\xBD\xA0") == std::vector<uint32_t>{0xF1, 0x01004F60}));  // ñ你
  CHECK(shs::RunKeysyms("\xFF").empty());  // malformed: nothing
}

TEST(TextKeyEventsAroundShift) {
  using V = std::vector<KeyEvent>;
  // Shifted level, nothing held: Shift around the key.
  CHECK((shs::TypedKeyEvents({30, true}, {}) == V{{42, true}, {30, true}, {30, false}, {42, false}}));
  // Plain level, nothing held.
  CHECK((shs::TypedKeyEvents({30, false}, {}) == V{{30, true}, {30, false}}));
  // Plain level while the client holds Right Shift: released around it.
  CHECK((shs::TypedKeyEvents({30, false}, {54}) == V{{54, false}, {30, true}, {30, false}, {54, true}}));
  // Shifted level with Shift held: just the key.
  CHECK((shs::TypedKeyEvents({30, true}, {42}) == V{{30, true}, {30, false}}));
}

TEST(TextPasteIsCtrlVWithTheKeymapsV) {
  using V = std::vector<KeyEvent>;
  CHECK((shs::PasteKeyEvents(KeyStroke{47, false}, {}) == V{{29, true}, {47, true}, {47, false}, {29, false}}));
  // Dvorak's V is elsewhere; no keymap: KEY_V.
  CHECK((shs::PasteKeyEvents(KeyStroke{52, false}, {}) == V{{29, true}, {52, true}, {52, false}, {29, false}}));
  CHECK((shs::PasteKeyEvents(std::nullopt, {42}) ==
         V{{42, false}, {29, true}, {47, true}, {47, false}, {29, false}, {42, true}}));
}
