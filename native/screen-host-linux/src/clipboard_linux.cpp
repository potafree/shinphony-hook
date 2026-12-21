#include "screen_host/clipboard_linux.h"

namespace shs {

const std::vector<std::string>& TextMimeTypes() {
  static const std::vector<std::string> none;
  return none;
}
std::string PickTextMime(const std::vector<std::string>&) { return {}; }
std::optional<std::string> ReadSelectionFd(int, size_t, int) { return std::nullopt; }
bool WriteSelectionFd(int, const std::string&, int) { return false; }
void ClipboardGuard::NoteOurs(const std::string&, int64_t) {}
bool ClipboardGuard::ShouldForward(const std::string&, int64_t) { return true; }
ClipboardCore::ClipboardCore(std::function<void()> own, std::function<void(std::string)> toClient)
    : own_(std::move(own)), toClient_(std::move(toClient)) {}
void ClipboardCore::SetFromClient(const std::string&, int64_t) {}
void ClipboardCore::BeginPaste(const std::string&, int64_t) {}
void ClipboardCore::EndPaste(int64_t) {}
void ClipboardCore::Poll(int64_t) {}
void ClipboardCore::ReadFromOther(const std::string&, int64_t) {}
std::string ClipboardCore::Offer() { return {}; }
void ClipboardCore::Served() {}
uint64_t ClipboardCore::served() { return 0; }
std::optional<std::string> ClipboardCore::known() { return std::nullopt; }
struct PortalClipboard::Impl {};
std::unique_ptr<PortalClipboard> PortalClipboard::Start(GDBusConnection*, const std::string&,
                                                        std::function<void(std::string)>) {
  return nullptr;
}
PortalClipboard::~PortalClipboard() = default;
void PortalClipboard::SetFromClient(const std::string&) {}
uint64_t PortalClipboard::BeginPaste(const std::string&) { return 0; }
bool PortalClipboard::WaitServed(uint64_t, int) { return false; }
void PortalClipboard::EndPaste() {}

}  // namespace shs
