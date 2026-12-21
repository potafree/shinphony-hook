#include "screen_host/keymap_linux.h"

namespace shs {

struct XkbKeymap::Impl {};

std::unique_ptr<XkbKeymap> XkbKeymap::FromNames(const std::string&, const std::string&) { return nullptr; }
std::unique_ptr<XkbKeymap> XkbKeymap::FromString(const std::string&) { return nullptr; }
XkbKeymap::~XkbKeymap() = default;
std::optional<KeyStroke> XkbKeymap::Lookup(uint32_t, uint32_t) const { return std::nullopt; }
std::optional<KeyStroke> XkbKeymap::LookupChar(uint32_t, uint32_t) const { return std::nullopt; }
uint32_t XkbKeymap::capsLockMask() const { return 0; }
uint32_t XkbKeymap::layouts() const { return 0; }
std::string XkbKeymap::AsString() const { return {}; }
uint32_t KeysymForCodePoint(uint32_t) { return 0; }

}  // namespace shs
