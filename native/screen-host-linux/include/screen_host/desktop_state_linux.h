// Whether the Linux desktop is shown or locked (engine C DesktopState 0x8E),
// and whether injected input reaches it (InputBlocked 0x8C).
//
// Locked: systemd-logind's graphical session says LockedHint
// (org.freedesktop.login1.Session, PropertiesChanged on the system bus), or
// the screen saver is active (org.freedesktop.ScreenSaver ActiveChanged /
// GetActive on the session bus; KDE's lock screen). The session is the one
// this process runs in when it is graphical, else the user's display
// session (org.freedesktop.login1.User.Display): the Hook App may run from
// systemd --user, outside any session.
//
// Input is blocked when the portal granted the screen cast but no keyboard
// or pointer (Start's devices), or the EIS seat took the devices away again.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "screen_host/session.h"

namespace shs {

DesktopState DesktopFromLinux(bool lockedHint, bool screenSaverActive);

// Reports a value when it differs from the last one (the first always).
class DesktopTracker {
 public:
  std::optional<DesktopState> SetLockedHint(bool locked);
  std::optional<DesktopState> SetScreenSaverActive(bool active);
  DesktopState state() const { return DesktopFromLinux(locked_, saver_); }

 private:
  std::optional<DesktopState> Changed();
  bool locked_ = false, saver_ = false;
  bool reported_ = false;
  DesktopState last_ = DesktopState::kActive;
};

// RemoteDesktop device types (Start's devices bitmask).
constexpr uint32_t kPortalKeyboard = 1, kPortalPointer = 2, kPortalTouchscreen = 4;

// What the EIS connection says about our devices.
enum class EisState {
  kNone,     // not in use (the D-Bus Notify* path)
  kWaiting,  // connected, no device resumed yet
  kReady,    // a pointer or keyboard device is emulating
  kRevoked,  // the devices were removed or paused again, or EIS disconnected
};

bool InputBlockedFrom(uint32_t portalDevices, EisState eis);

class InputBlockedTracker {
 public:
  // The new blocked state when it changed (starts unblocked).
  std::optional<bool> Update(uint32_t portalDevices, EisState eis);
  bool blocked() const { return blocked_; }

 private:
  bool blocked_ = false;
};

// Watches logind and the screen saver on its own thread.
class DesktopMonitor {
 public:
  struct Options {
    // Bus addresses; empty: the system bus (logind) and the session bus.
    std::string systemBus, sessionBus;
    // Our pid (GetSessionByPID) and uid (GetUser); 0: this process's.
    uint32_t pid = 0, uid = 0;
  };
  // changed runs on the monitor's thread for every change of the state.
  static std::unique_ptr<DesktopMonitor> Start(const Options& options, std::function<void(DesktopState)> changed);
  ~DesktopMonitor();
  DesktopState state();
  // The logind session watched; empty when none was found.
  std::string sessionPath();

  struct Impl;

 private:
  DesktopMonitor() = default;
  std::unique_ptr<Impl> impl_;
};

}  // namespace shs
