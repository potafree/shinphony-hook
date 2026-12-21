// XKB keymaps (xkbcommon.org API: xkb_keymap_key_for_each,
// xkb_keymap_key_get_syms_by_level, xkb_keymap_key_get_mods_for_level): the
// reverse of what a compositor does with a key press. Which evdev key, at
// which shift level, types a keysym in the seat's keymap (the one the EIS
// keyboard device announces, or one compiled from layout names).
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace shs {

// XKB keycodes are evdev codes + 8 (the X11 tradition xkbcommon keeps).
constexpr uint32_t kXkbEvdevOffset = 8;

// linux/input-event-codes.h values the injector uses.
constexpr uint32_t kEvdevLeftShift = 42, kEvdevRightShift = 54, kEvdevLeftCtrl = 29, kEvdevEnter = 28,
                   kEvdevV = 47;
constexpr uint32_t kBtnLeft = 0x110, kBtnRight = 0x111, kBtnMiddle = 0x112;

struct KeyStroke {
  uint32_t evdev = 0;
  bool shift = false;  // the level needs Shift
  bool operator==(const KeyStroke&) const = default;
};

class XkbKeymap {
 public:
  // Compiled from RMLVO names; empty strings take xkbcommon's defaults
  // (XKB_DEFAULT_LAYOUT and friends, else "us"). nullptr when it fails
  // (no XKB data installed, an unknown layout).
  static std::unique_ptr<XkbKeymap> FromNames(const std::string& layout, const std::string& variant = "");
  // A keymap in XKB text format (what an EIS keyboard device sends).
  static std::unique_ptr<XkbKeymap> FromString(const std::string& text);
  ~XkbKeymap();
  XkbKeymap(const XkbKeymap&) = delete;
  XkbKeymap& operator=(const XkbKeymap&) = delete;

  // The key that types keysym in this layout group with no modifier or with
  // Shift only (AltGr, Ctrl and the rest do not count), among key codes an
  // X11 client can get too (8-255); the unshifted level wins, then the
  // lower level, then the lower key code.
  std::optional<KeyStroke> Lookup(uint32_t keysym, uint32_t group = 0) const;
  // The same for a Unicode code point (through its keysym).
  std::optional<KeyStroke> LookupChar(uint32_t codePoint, uint32_t group = 0) const;
  // Bit of the Lock (Caps Lock) modifier in xkb_mod_mask_t, 0 when none.
  uint32_t capsLockMask() const;
  uint32_t layouts() const;
  // The keymap in XKB text format.
  std::string AsString() const;

 private:
  XkbKeymap() = default;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// xkb_utf32_to_keysym: the Latin-1 and legacy keysyms where they exist,
// else 0x01000000 | code point; 0 for an invalid code point.
uint32_t KeysymForCodePoint(uint32_t codePoint);

}  // namespace shs
