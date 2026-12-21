#include "screen_host/desktop_state_linux.h"

namespace shs {

DesktopState DesktopFromLinux(bool, bool) { return DesktopState::kActive; }
std::optional<DesktopState> DesktopTracker::Changed() { return std::nullopt; }
std::optional<DesktopState> DesktopTracker::SetLockedHint(bool) { return std::nullopt; }
std::optional<DesktopState> DesktopTracker::SetScreenSaverActive(bool) { return std::nullopt; }
bool InputBlockedFrom(uint32_t, EisState) { return false; }
std::optional<bool> InputBlockedTracker::Update(uint32_t, EisState) { return std::nullopt; }
struct DesktopMonitor::Impl {};
std::unique_ptr<DesktopMonitor> DesktopMonitor::Start(const Options&, std::function<void(DesktopState)>) {
  return nullptr;
}
DesktopMonitor::~DesktopMonitor() = default;
DesktopState DesktopMonitor::state() { return DesktopState::kActive; }
std::string DesktopMonitor::sessionPath() { return {}; }

}  // namespace shs
