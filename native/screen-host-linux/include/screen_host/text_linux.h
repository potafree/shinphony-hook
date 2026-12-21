// Committed text (engine C Text 0x14) on Linux, one character at a time as
// the session hands it over, in tiers:
//
//  1. A character the seat's XKB keymap types with at most Shift (and a line
//     break, as Return) goes as real key events: libei, or the portal's
//     NotifyKeyboardKeycode. Shift is pressed and released around it; a
//     Shift the client holds is released around a key without Shift and
//     pressed again after (as the Windows host does, input_map.h).
//  2. Anything else (other scripts, emoji, ZWJ sequences, accents the
//     layout has no key for) is pasted: consecutive such characters are put
//     on the clipboard as one run (org.freedesktop.portal.Clipboard
//     SetSelection) and Ctrl+V is pressed; the clipboard is restored after.
//  3. Without the portal's clipboard, each code point goes as its keysym
//     (NotifyKeyboardKeysym, 0x01000000 | code point), when the D-Bus input
//     path is in use (libei has no keysym events).
//  Otherwise the character is dropped.
//
// With Ctrl, Alt or Super held a character never goes as its key (it would
// be a shortcut): it takes tier 3 when it can, else tier 2.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "screen_host/keymap_linux.h"

namespace shs {

struct HeldKeys {
  bool shift = false;  // the client holds a Shift key down
  bool other = false;  // Ctrl, Alt, Super or AltGr
  bool capsLock = false;
};

// The keymap's answer for a code point (XkbKeymap::LookupChar).
using CharLookup = std::function<std::optional<KeyStroke>(uint32_t codePoint)>;

struct TextRoute {
  enum Kind { kKey, kUnicode, kNothing };
  Kind kind = kNothing;
  KeyStroke key;          // kKey
  std::string utf8;       // kUnicode: the character
  bool operator==(const TextRoute&) const = default;
};

// One character (one code point, or "\r\n").
TextRoute RouteCharacter(std::string_view character, const CharLookup& lookup, const HeldKeys& held);

// How a run of kUnicode characters goes out.
enum class UnicodeTier { kPaste, kKeysym, kDrop };
UnicodeTier ChooseUnicodeTier(bool clipboard, bool keysyms, bool otherHeld);

// The keysyms of a run's code points (tier 3), in order.
std::vector<uint32_t> RunKeysyms(std::string_view utf8);

// A key event of a typed character, and which of them a typed key needs
// around it: Shift pressed and released for a shifted level, a held Shift
// released around an unshifted one.
struct KeyEvent {
  uint32_t evdev = 0;
  bool down = false;
  bool operator==(const KeyEvent&) const = default;
};
// heldShift: the Shift keys the client holds (evdev codes), pressed again after.
std::vector<KeyEvent> TypedKeyEvents(const KeyStroke& key, const std::vector<uint32_t>& heldShift);

// Ctrl+V with the keymap's V (evdev KEY_V when the keymap has none), a held
// Shift released around it.
std::vector<KeyEvent> PasteKeyEvents(std::optional<KeyStroke> v, const std::vector<uint32_t>& heldShift);

}  // namespace shs
