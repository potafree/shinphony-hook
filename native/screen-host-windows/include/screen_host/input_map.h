// Platform-independent input mapping for the Windows host: X11 keysyms to
// set-1 scan codes (US positions, as the macOS host's US key codes) or
// Unicode characters, committed text into key runs, and video pixels to
// SendInput's absolute coordinates.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace shs {

struct KeyAction {
  enum Kind { kNone, kScan, kUnicode };
  Kind kind = kNone;
  uint16_t scan = 0;     // set-1 make code without the E0 prefix
  bool extended = false; // E0-prefixed key
  std::u16string text;   // kUnicode: the character's UTF-16 units
};

KeyAction MapKeysym(uint32_t keysym);

// Committed text as typed: runs of at most kMaxTextUnits UTF-16 units (a
// surrogate pair is never split) and line breaks ("\n", "\r", "\r\n") as Return.
constexpr size_t kMaxTextUnits = 20;
struct TextPiece {
  bool isReturn = false;
  std::u16string units;
};
std::vector<TextPiece> SplitText(std::string_view utf8);

// Committed text one character at a time (UTF-8 each; "\r\n" stays one).
std::vector<std::string> TextCharacters(std::string_view utf8);

// The key the foreground window's keyboard layout types a character with
// (VkKeyScanExW): a virtual key, its scan code, and whether Shift goes with
// it. The lookup returns nullopt when the layout cannot type the character
// with at most Shift (no key, AltGr or Ctrl, a dead key).
struct LayoutKey {
  uint8_t vk = 0;
  uint16_t scan = 0;
  bool shift = false;
};
using LayoutLookup = std::function<std::optional<LayoutKey>(uint32_t codePoint)>;

// Modifiers the client holds down through this host (sticky keys from the
// phone's key bar), and Caps Lock.
struct HeldModifiers {
  bool leftShift = false, rightShift = false;
  bool other = false;  // Ctrl, Alt or Windows
  bool capsLock = false;
};

struct TypedKey {
  enum Kind : uint8_t { kVk, kScan, kUnicode };
  Kind kind = kVk;
  uint16_t code = 0;  // kVk: the virtual key; kScan: the scan code; kUnicode: a UTF-16 unit
  uint16_t scan = 0;  // kVk: its scan code
  bool extended = false;
  bool down = false;
  bool operator==(const TypedKey&) const = default;
};

// One character's key events, each inner vector one SendInput.
//
// Why real keys: an app that reads its input late (Windows 11 Notepad) reads
// every VK_PACKET it has not read yet as the newest one, so Unicode events
// typed " tierb ok" as " bbbbb kk" even 8 ms apart. A real key event carries
// its own key, and Shift is read in order with it, so a character the layout
// can type goes as its key (Shift pressed and released around it; a held
// Shift released around a key without Shift and pressed again after).
// The rest (emoji, other scripts, held Ctrl/Alt/Windows, and with Caps Lock
// on anything but A-Z) goes as Unicode, each down and each up in its own
// SendInput. A line break is Return.
std::vector<std::vector<TypedKey>> CharacterKeys(std::string_view character, const LayoutLookup& layout,
                                                 const HeldModifiers& held);

struct DisplayGeometry {
  int left = 0, top = 0, width = 0, height = 0;                      // the captured display
  int virtualLeft = 0, virtualTop = 0, virtualWidth = 0, virtualHeight = 0;  // the virtual desktop
};
struct AbsolutePoint {
  int x = 0, y = 0;  // 0..65535 over the virtual desktop (MOUSEEVENTF_VIRTUALDESK)
};
// Video pixel (x, y) of a videoW x videoH picture of the display.
AbsolutePoint PointerToAbsolute(int x, int y, int videoW, int videoH, const DisplayGeometry& g);

// Wheel steps -> mouseData (WHEEL_DELTA units) with engine C's directions.
int WheelDelta(int dy);
int HWheelDelta(int dx);

}  // namespace shs
