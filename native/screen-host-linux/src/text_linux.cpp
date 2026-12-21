#include "screen_host/text_linux.h"

namespace shs {

namespace {

// Decodes UTF-8 (the session passes well-formed text); malformed bytes are
// skipped.
std::vector<uint32_t> CodePointsOf(std::string_view s) {
  std::vector<uint32_t> out;
  for (size_t i = 0; i < s.size();) {
    const auto c = static_cast<uint8_t>(s[i]);
    size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
    if (len == 0 || i + len > s.size()) {
      ++i;
      continue;
    }
    uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1F) : len == 3 ? (c & 0x0F) : (c & 0x07);
    bool ok = true;
    for (size_t k = 1; k < len; ++k) {
      const auto b = static_cast<uint8_t>(s[i + k]);
      if ((b & 0xC0) != 0x80) ok = false;
      cp = (cp << 6) | (b & 0x3F);
    }
    if (ok) out.push_back(cp);
    i += ok ? len : 1;
  }
  return out;
}

bool AsciiLetter(uint32_t cp) { return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z'); }

}  // namespace

TextRoute RouteCharacter(std::string_view ch, const CharLookup& lookup, const HeldKeys& held) {
  TextRoute r;
  const std::vector<uint32_t> cps = CodePointsOf(ch);
  if (cps.empty()) return r;
  if (cps[0] == '\r' || cps[0] == '\n') {
    r.kind = TextRoute::kKey;
    r.key = KeyStroke{kEvdevEnter, false};
    return r;
  }
  if (cps.size() == 1 && cps[0] >= 0x20 && cps[0] != 0x7F && !held.other && lookup) {
    if (std::optional<KeyStroke> k = lookup(cps[0])) {
      // Caps Lock turns the letters' level around; other keys are not
      // touched by it in the usual keymaps, but only letters are trusted.
      if (held.capsLock) {
        if (AsciiLetter(cps[0])) {
          k->shift = !k->shift;
        } else if (cps[0] >= 0x80) {
          k.reset();
        }
      }
      if (k) {
        r.kind = TextRoute::kKey;
        r.key = *k;
        return r;
      }
    }
  }
  if (cps[0] < 0x20 || cps[0] == 0x7F) return r;  // other control characters: nothing
  r.kind = TextRoute::kUnicode;
  r.utf8 = std::string(ch);
  return r;
}

UnicodeTier ChooseUnicodeTier(bool clipboard, bool keysyms, bool otherHeld) {
  if (otherHeld && keysyms) return UnicodeTier::kKeysym;
  if (clipboard) return UnicodeTier::kPaste;
  if (keysyms) return UnicodeTier::kKeysym;
  return UnicodeTier::kDrop;
}

std::vector<uint32_t> RunKeysyms(std::string_view utf8) {
  std::vector<uint32_t> out;
  for (uint32_t cp : CodePointsOf(utf8)) {
    if (const uint32_t sym = KeysymForCodePoint(cp)) out.push_back(sym);
  }
  return out;
}

std::vector<KeyEvent> TypedKeyEvents(const KeyStroke& key, const std::vector<uint32_t>& heldShift) {
  std::vector<KeyEvent> out;
  const bool shiftHeld = !heldShift.empty();
  if (key.shift && !shiftHeld) out.push_back({kEvdevLeftShift, true});
  if (!key.shift && shiftHeld) {
    for (uint32_t s : heldShift) out.push_back({s, false});
  }
  out.push_back({key.evdev, true});
  out.push_back({key.evdev, false});
  if (key.shift && !shiftHeld) out.push_back({kEvdevLeftShift, false});
  if (!key.shift && shiftHeld) {
    for (uint32_t s : heldShift) out.push_back({s, true});
  }
  return out;
}

std::vector<KeyEvent> PasteKeyEvents(std::optional<KeyStroke> v, const std::vector<uint32_t>& heldShift) {
  const uint32_t code = v ? v->evdev : kEvdevV;
  std::vector<KeyEvent> out;
  for (uint32_t s : heldShift) out.push_back({s, false});
  out.push_back({kEvdevLeftCtrl, true});
  out.push_back({code, true});
  out.push_back({code, false});
  out.push_back({kEvdevLeftCtrl, false});
  for (uint32_t s : heldShift) out.push_back({s, true});
  return out;
}

}  // namespace shs
