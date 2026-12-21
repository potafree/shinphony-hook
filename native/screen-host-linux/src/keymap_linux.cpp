#include "screen_host/keymap_linux.h"

#include <xkbcommon/xkbcommon.h>

#include <cstdlib>
#include <map>
#include <utility>

namespace shs {

struct XkbKeymap::Impl {
  xkb_context* context = nullptr;
  xkb_keymap* keymap = nullptr;
  xkb_mod_mask_t shift = 0, caps = 0;
  // (group, keysym) -> the best key.
  std::map<std::pair<uint32_t, uint32_t>, std::pair<int, KeyStroke>> index;

  ~Impl() {
    if (keymap) xkb_keymap_unref(keymap);
    if (context) xkb_context_unref(context);
  }

  void Build() {
    const xkb_mod_index_t s = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_SHIFT);
    const xkb_mod_index_t c = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_CAPS);
    shift = s == XKB_MOD_INVALID ? 0 : (xkb_mod_mask_t{1} << s);
    caps = c == XKB_MOD_INVALID ? 0 : (xkb_mod_mask_t{1} << c);
    xkb_keymap_key_for_each(
        keymap,
        [](xkb_keymap* km, xkb_keycode_t key, void* data) {
          auto* self = static_cast<Impl*>(data);
          // X11 key codes stop at 255 (Xwayland clients cannot get the rest).
          if (key < kXkbEvdevOffset || key > 255) return;
          const xkb_layout_index_t groups = xkb_keymap_num_layouts_for_key(km, key);
          for (xkb_layout_index_t g = 0; g < groups; ++g) {
            const xkb_level_index_t levels = xkb_keymap_num_levels_for_key(km, key, g);
            for (xkb_level_index_t l = 0; l < levels; ++l) {
              xkb_mod_mask_t masks[16];
              const size_t n = xkb_keymap_key_get_mods_for_level(km, key, g, l, masks, 16);
              bool plain = n == 0 && l == 0, shifted = false;
              for (size_t i = 0; i < n; ++i) {
                if (masks[i] == 0) plain = true;
                else if (masks[i] == self->shift) shifted = true;
              }
              if (!plain && !shifted) continue;
              const xkb_keysym_t* syms = nullptr;
              const int count = xkb_keymap_key_get_syms_by_level(km, key, g, l, &syms);
              if (count != 1) continue;  // a level that types several keysyms is no single key
              const KeyStroke ks{key - kXkbEvdevOffset, !plain};
              // Rank: unshifted first, then the lower level, then the lower key.
              const int rank = (plain ? 0 : 1 << 20) + static_cast<int>(l) * 4096 + static_cast<int>(key);
              auto it = self->index.find({g, syms[0]});
              if (it == self->index.end() || rank < it->second.first) self->index[{g, syms[0]}] = {rank, ks};
            }
          }
        },
        this);
  }
};

std::unique_ptr<XkbKeymap> XkbKeymap::FromNames(const std::string& layout, const std::string& variant) {
  xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!ctx) return nullptr;
  xkb_rule_names names{};
  names.layout = layout.empty() ? nullptr : layout.c_str();
  names.variant = variant.empty() ? nullptr : variant.c_str();
  xkb_keymap* km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!km) {
    xkb_context_unref(ctx);
    return nullptr;
  }
  std::unique_ptr<XkbKeymap> out(new XkbKeymap());
  out->impl_ = std::make_unique<Impl>();
  out->impl_->context = ctx;
  out->impl_->keymap = km;
  out->impl_->Build();
  return out;
}

std::unique_ptr<XkbKeymap> XkbKeymap::FromString(const std::string& text) {
  xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!ctx) return nullptr;
  xkb_keymap* km = xkb_keymap_new_from_buffer(ctx, text.data(), text.size(), XKB_KEYMAP_FORMAT_TEXT_V1,
                                              XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!km) {
    xkb_context_unref(ctx);
    return nullptr;
  }
  std::unique_ptr<XkbKeymap> out(new XkbKeymap());
  out->impl_ = std::make_unique<Impl>();
  out->impl_->context = ctx;
  out->impl_->keymap = km;
  out->impl_->Build();
  return out;
}

XkbKeymap::~XkbKeymap() = default;

std::optional<KeyStroke> XkbKeymap::Lookup(uint32_t keysym, uint32_t group) const {
  auto it = impl_->index.find({group, keysym});
  if (it == impl_->index.end() && group != 0) it = impl_->index.find({0, keysym});
  if (it == impl_->index.end()) return std::nullopt;
  return it->second.second;
}

std::optional<KeyStroke> XkbKeymap::LookupChar(uint32_t codePoint, uint32_t group) const {
  const uint32_t sym = KeysymForCodePoint(codePoint);
  if (sym == 0) return std::nullopt;
  return Lookup(sym, group);
}

uint32_t XkbKeymap::capsLockMask() const { return impl_->caps; }

uint32_t XkbKeymap::layouts() const { return xkb_keymap_num_layouts(impl_->keymap); }

std::string XkbKeymap::AsString() const {
  char* s = xkb_keymap_get_as_string(impl_->keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
  std::string out = s ? s : "";
  free(s);
  return out;
}

uint32_t KeysymForCodePoint(uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
  return xkb_utf32_to_keysym(cp);
}

}  // namespace shs
