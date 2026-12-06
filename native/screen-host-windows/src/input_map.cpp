#include "screen_host/input_map.h"

#include <algorithm>

namespace shs {

namespace {

struct Named {
  uint32_t keysym;
  uint16_t scan;
  bool extended;
};

// Set-1 make codes (US keyboard positions).
constexpr Named kNamed[] = {
    {0xff0d, 0x1C, false},  // Return
    {0xff8d, 0x1C, true},   // KP_Enter
    {0xff09, 0x0F, false},  // Tab
    {0xff1b, 0x01, false},  // Escape
    {0xff08, 0x0E, false},  // BackSpace
    {0xffff, 0x53, true},   // Delete
    {0xff63, 0x52, true},   // Insert
    {0xff50, 0x47, true},   // Home
    {0xff57, 0x4F, true},   // End
    {0xff55, 0x49, true},   // Page_Up
    {0xff56, 0x51, true},   // Page_Down
    {0xff51, 0x4B, true},   // Left
    {0xff52, 0x48, true},   // Up
    {0xff53, 0x4D, true},   // Right
    {0xff54, 0x50, true},   // Down
    {0xff61, 0x37, true},   // Print
    {0xff67, 0x5D, true},   // Menu
    {0xffe1, 0x2A, false},  // Shift_L
    {0xffe2, 0x36, false},  // Shift_R
    {0xffe3, 0x1D, false},  // Control_L
    {0xffe4, 0x1D, true},   // Control_R
    {0xffe5, 0x3A, false},  // Caps_Lock
    {0xffe7, 0x38, false},  // Meta_L -> Alt
    {0xffe8, 0x38, true},   // Meta_R
    {0xffe9, 0x38, false},  // Alt_L
    {0xffea, 0x38, true},   // Alt_R
    {0xffeb, 0x5B, true},   // Super_L -> Windows key (the macOS host's Command)
    {0xffec, 0x5C, true},   // Super_R
    {0xffed, 0x5B, true},   // Hyper_L
    {0xffee, 0x5C, true},   // Hyper_R
    {0x20, 0x39, false},    // space
};

constexpr uint16_t kLetters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                   0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
constexpr uint16_t kDigits[10] = {0x0B, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A};

struct Punct {
  char c;
  uint16_t scan;
};
constexpr Punct kPunct[] = {{'-', 0x0C}, {'=', 0x0D}, {'[', 0x1A}, {']', 0x1B}, {'\\', 0x2B}, {';', 0x27},
                            {'\'', 0x28}, {',', 0x33}, {'.', 0x34}, {'/', 0x35}, {'`', 0x29}};

void AppendUtf16(uint32_t cp, std::u16string* out) {
  if (cp < 0x10000) {
    out->push_back(static_cast<char16_t>(cp));
  } else {
    cp -= 0x10000;
    out->push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
    out->push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
  }
}

// Decodes well-formed UTF-8 (the protocol already checked it); a bad byte
// becomes U+FFFD.
std::vector<uint32_t> CodePoints(std::string_view s) {
  std::vector<uint32_t> out;
  for (size_t i = 0; i < s.size();) {
    const auto c = static_cast<uint8_t>(s[i]);
    size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
    if (len == 0 || i + len > s.size()) {
      out.push_back(0xFFFD);
      ++i;
      continue;
    }
    uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1F) : len == 3 ? (c & 0x0F) : (c & 0x07);
    for (size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<uint8_t>(s[i + k]) & 0x3F);
    out.push_back(cp);
    i += len;
  }
  return out;
}

}  // namespace

KeyAction MapKeysym(uint32_t keysym) {
  KeyAction a;
  for (const Named& n : kNamed) {
    if (n.keysym == keysym) {
      a.kind = KeyAction::kScan;
      a.scan = n.scan;
      a.extended = n.extended;
      return a;
    }
  }
  if (keysym >= 0xffbe && keysym <= 0xffc9) {  // F1..F12
    static constexpr uint16_t kF[12] = {0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58};
    a.kind = KeyAction::kScan;
    a.scan = kF[keysym - 0xffbe];
    return a;
  }
  if (keysym >= 'a' && keysym <= 'z') {
    a.kind = KeyAction::kScan;
    a.scan = kLetters[keysym - 'a'];
    return a;
  }
  if (keysym >= 'A' && keysym <= 'Z') {
    a.kind = KeyAction::kScan;
    a.scan = kLetters[keysym - 'A'];
    return a;
  }
  if (keysym >= '0' && keysym <= '9') {
    a.kind = KeyAction::kScan;
    a.scan = kDigits[keysym - '0'];
    return a;
  }
  for (const Punct& p : kPunct) {
    if (static_cast<uint32_t>(static_cast<unsigned char>(p.c)) == keysym) {
      a.kind = KeyAction::kScan;
      a.scan = p.scan;
      return a;
    }
  }
  // Latin-1 keysyms are the code point; 0x01000000 + code point for the rest.
  uint32_t cp = 0;
  if ((keysym >= 0x21 && keysym <= 0x7E) || (keysym >= 0xA0 && keysym <= 0xFF)) {
    cp = keysym;
  } else if (keysym >= 0x01000000) {
    cp = keysym - 0x01000000;
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0) || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return a;
  } else {
    return a;
  }
  a.kind = KeyAction::kUnicode;
  AppendUtf16(cp, &a.text);
  return a;
}

std::vector<TextPiece> SplitText(std::string_view utf8) {
  std::vector<TextPiece> out;
  const std::vector<uint32_t> cps = CodePoints(utf8);
  TextPiece run;
  auto flush = [&] {
    if (!run.units.empty()) out.push_back(std::move(run));
    run = TextPiece{};
  };
  for (size_t i = 0; i < cps.size(); ++i) {
    const uint32_t cp = cps[i];
    if (cp == '\r' || cp == '\n') {
      flush();
      out.push_back(TextPiece{true, {}});
      if (cp == '\r' && i + 1 < cps.size() && cps[i + 1] == '\n') ++i;
      continue;
    }
    const size_t need = cp >= 0x10000 ? 2 : 1;
    if (run.units.size() + need > kMaxTextUnits) flush();
    AppendUtf16(cp, &run.units);
  }
  flush();
  return out;
}

std::vector<std::string> TextCharacters(std::string_view utf8) {
  std::vector<std::string> out;
  for (size_t i = 0; i < utf8.size();) {
    const auto c = static_cast<uint8_t>(utf8[i]);
    size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
    if (i + len > utf8.size()) len = 1;
    if (c == '\r' && i + 1 < utf8.size() && utf8[i + 1] == '\n') len = 2;
    out.emplace_back(utf8.substr(i, len));
    i += len;
  }
  return out;
}

std::vector<std::vector<TypedKey>> CharacterKeys(std::string_view character, const LayoutLookup& layout,
                                                 const HeldModifiers& held) {
  constexpr uint16_t kLeftShift = 0x2A, kRightShift = 0x36, kReturn = 0x1C;
  const auto scan = [](uint16_t code, bool down) { return TypedKey{TypedKey::kScan, code, 0, false, down}; };
  std::vector<std::vector<TypedKey>> out;
  const std::vector<uint32_t> cps = CodePoints(character);
  if (cps.empty()) return out;
  if (cps[0] == '\r' || cps[0] == '\n') {
    out.push_back({scan(kReturn, true), scan(kReturn, false)});
    return out;
  }
  std::optional<LayoutKey> key;
  if (cps.size() == 1 && cps[0] >= 0x20 && cps[0] != 0x7F && !held.other && layout) key = layout(cps[0]);
  if (key && held.capsLock) {
    if (key->vk >= 'A' && key->vk <= 'Z') {
      key->shift = !key->shift;
    } else {
      key.reset();
    }
  }
  if (!key) {
    std::u16string units;
    for (uint32_t cp : cps) AppendUtf16(cp, &units);
    for (char16_t u : units) {
      out.push_back({TypedKey{TypedKey::kUnicode, u, 0, false, true}});
      out.push_back({TypedKey{TypedKey::kUnicode, u, 0, false, false}});
    }
    return out;
  }
  const bool heldShift = held.leftShift || held.rightShift;
  std::vector<TypedKey> batch;
  const auto shifts = [&](bool down) {
    if (!heldShift) {
      batch.push_back(scan(kLeftShift, down));
      return;
    }
    if (held.leftShift) batch.push_back(scan(kLeftShift, down));
    if (held.rightShift) batch.push_back(scan(kRightShift, down));
  };
  // Shift needed and not held: press it; held and not needed: release it.
  const bool change = key->shift != heldShift;
  if (change) shifts(key->shift);
  batch.push_back(TypedKey{TypedKey::kVk, key->vk, key->scan, false, true});
  batch.push_back(TypedKey{TypedKey::kVk, key->vk, key->scan, false, false});
  if (change) shifts(!key->shift);
  out.push_back(std::move(batch));
  return out;
}

AbsolutePoint PointerToAbsolute(int x, int y, int videoW, int videoH, const DisplayGeometry& g) {
  const auto scale = [](int v, int videoSize, int displaySize) {
    v = std::clamp(v, 0, std::max(0, videoSize - 1));
    if (videoSize <= 1) return 0;
    return static_cast<int>(static_cast<int64_t>(v) * (displaySize - 1) / (videoSize - 1));
  };
  const int px = g.left + scale(x, videoW, g.width) - g.virtualLeft;
  const int py = g.top + scale(y, videoH, g.height) - g.virtualTop;
  const auto norm = [](int v, int size) {
    if (size <= 1) return 0;
    return static_cast<int>((static_cast<int64_t>(std::clamp(v, 0, size - 1)) * 65535 + (size - 1) / 2) /
                            (size - 1));
  };
  return {norm(px, g.virtualWidth), norm(py, g.virtualHeight)};
}

int WheelDelta(int dy) { return -dy * 120; }

int HWheelDelta(int dx) { return dx * 120; }

}  // namespace shs
