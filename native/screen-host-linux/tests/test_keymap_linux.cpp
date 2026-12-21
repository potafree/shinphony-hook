// XKB reverse lookup: which evdev key (and Shift level) types a keysym, in
// keymaps compiled from layout names and in a keymap sent as text (the EIS
// keyboard's). Needs the XKB data (xkb-data / xkeyboard-config).
#include <optional>

#include "check.h"
#include "screen_host/keymap_linux.h"

namespace {

using shs::KeyStroke;

// linux/input-event-codes.h
constexpr uint32_t KEY_ESC = 1, KEY_1 = 2, KEY_BACKSPACE = 14, KEY_TAB = 15, KEY_Q = 16, KEY_E = 18, KEY_Y = 21,
                   KEY_LEFTBRACE = 26, KEY_ENTER = 28, KEY_LEFTCTRL = 29, KEY_A = 30, KEY_LEFTSHIFT = 42,
                   KEY_Z = 44, KEY_V = 47, KEY_SPACE = 57, KEY_F5 = 63, KEY_LEFT = 105;

bool Is(std::optional<KeyStroke> k, uint32_t evdev, bool shift) { return k && k->evdev == evdev && k->shift == shift; }

}  // namespace

TEST(KeymapUsTypesAsciiWithAtMostShift) {
  auto km = shs::XkbKeymap::FromNames("us");
  CHECK(km != nullptr);
  if (!km) return;
  CHECK(Is(km->Lookup(0x61), KEY_A, false));  // a
  CHECK(Is(km->Lookup(0x41), KEY_A, true));   // A
  CHECK(Is(km->Lookup(0x21), KEY_1, true));   // !
  CHECK(Is(km->Lookup(0x20), KEY_SPACE, false));
  CHECK(Is(km->Lookup(0x76), KEY_V, false));  // v
  CHECK(Is(km->LookupChar('z'), KEY_Z, false));
  CHECK(Is(km->LookupChar('Y'), KEY_Y, true));
  // Character keysyms only: an accent the layout has no key for is none.
  CHECK(!km->LookupChar(0xF1));  // ñ
  CHECK(!km->LookupChar(0x4F60));  // 你
  CHECK(!km->LookupChar(0x1F44B));  // 👋
}

TEST(KeymapUsFunctionAndModifierKeysyms) {
  auto km = shs::XkbKeymap::FromNames("us");
  CHECK(km != nullptr);
  if (!km) return;
  CHECK(Is(km->Lookup(0xff0d), KEY_ENTER, false));      // Return
  CHECK(Is(km->Lookup(0xff08), KEY_BACKSPACE, false));  // BackSpace
  CHECK(Is(km->Lookup(0xff09), KEY_TAB, false));        // Tab
  CHECK(Is(km->Lookup(0xff1b), KEY_ESC, false));        // Escape
  CHECK(Is(km->Lookup(0xffe3), KEY_LEFTCTRL, false));   // Control_L
  CHECK(Is(km->Lookup(0xffe1), KEY_LEFTSHIFT, false));  // Shift_L
  CHECK(Is(km->Lookup(0xffc2), KEY_F5, false));         // F5
  CHECK(Is(km->Lookup(0xff51), KEY_LEFT, false));       // Left
  CHECK(km->capsLockMask() != 0);
}

TEST(KeymapGermanSwapsYZAndHasUmlautsButNotAltGr) {
  auto km = shs::XkbKeymap::FromNames("de");
  CHECK(km != nullptr);
  if (!km) return;
  CHECK(Is(km->LookupChar('z'), KEY_Y, false));
  CHECK(Is(km->LookupChar('y'), KEY_Z, false));
  CHECK(Is(km->LookupChar(0xFC), KEY_LEFTBRACE, false));  // ü
  CHECK(Is(km->LookupChar(0xDC), KEY_LEFTBRACE, true));   // Ü
  // AltGr levels are not typed as keys: @ (AltGr+Q) and € (AltGr+E).
  CHECK(!km->LookupChar('@'));
  CHECK(!km->LookupChar(0x20AC));
  (void)KEY_Q;
  (void)KEY_E;
}

TEST(KeymapFromTheTextAnEisKeyboardSends) {
  auto de = shs::XkbKeymap::FromNames("de");
  CHECK(de != nullptr);
  if (!de) return;
  const std::string text = de->AsString();
  CHECK(text.find("xkb_keymap") != std::string::npos);
  auto km = shs::XkbKeymap::FromString(text);
  CHECK(km != nullptr);
  if (!km) return;
  CHECK(Is(km->LookupChar('z'), KEY_Y, false));
  CHECK(Is(km->Lookup(0xff0d), KEY_ENTER, false));
  CHECK(shs::XkbKeymap::FromString("not a keymap") == nullptr);
}

TEST(KeymapSecondLayoutGroup) {
  auto km = shs::XkbKeymap::FromNames("us,ru");
  CHECK(km != nullptr);
  if (!km) return;
  CHECK(km->layouts() == 2);
  // Cyrillic ф is on the A key in the second group only.
  CHECK(!km->LookupChar(0x0444, 0));
  CHECK(Is(km->LookupChar(0x0444, 1), KEY_A, false));
  CHECK(Is(km->LookupChar('a', 0), KEY_A, false));
}

TEST(KeysymsForCodePoints) {
  CHECK(shs::KeysymForCodePoint('a') == 0x61);
  CHECK(shs::KeysymForCodePoint(0xE9) == 0xE9);              // é: Latin-1 keysym
  CHECK(shs::KeysymForCodePoint(0x20AC) == 0x20AC);          // EuroSign
  CHECK(shs::KeysymForCodePoint(0x4F60) == 0x01004F60);      // 你
  CHECK(shs::KeysymForCodePoint(0x1F44B) == 0x0101F44B);     // 👋
  CHECK(shs::KeysymForCodePoint(0) == 0);
  CHECK(shs::KeysymForCodePoint(0xD800) == 0);               // a surrogate
  CHECK(shs::KeysymForCodePoint(0x110000) == 0);
}
