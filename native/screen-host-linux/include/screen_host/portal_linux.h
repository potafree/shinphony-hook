// The XDG desktop portal for screen and input (flatpak.github.io/
// xdg-desktop-portal: org.freedesktop.portal.RemoteDesktop v2, ScreenCast,
// Clipboard, Request, Session): one combined session, so one approval and
// one restore token cover the screen cast and input devices.
//
//   CreateSession -> SelectDevices (keyboard | pointer | touchscreen,
//   persist_mode 2, the saved restore_token) -> SelectSources (one monitor,
//   cursor as metadata when offered, else embedded) -> RequestClipboard
//   (when the portal has it) -> Start -> OpenPipeWireRemote.
//
// Every Start returns a new restore token (single use); it is saved right
// away in <state>/screen-host/portal-token.json (0600, atomic).
//
// docs/screen-protocol.md: a client's connection never opens a dialog. A
// non-interactive open needs a saved token and a Start that completes in
// 2.5 s; otherwise the pending request is closed at once (the portal's
// dialog goes away with it), the stale token is cleared and the open fails
// as "permission missing". Only the user's action on this desktop (the
// Hook App's Allow) opens interactively.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

typedef struct _GDBusConnection GDBusConnection;

namespace shs {

// portal-token.json: {"v":1,"restoreToken":"<token>"}.
std::optional<std::string> ReadPortalToken(const std::string& stateDir);
bool WritePortalToken(const std::string& stateDir, const std::string& token);
void ClearPortalToken(const std::string& stateDir);
// Tokens as portals make them (UUIDs): 1-256 of [A-Za-z0-9_.-].
bool ValidPortalToken(const std::string& token);

struct PortalStream {
  uint32_t nodeId = 0;
  int x = 0, y = 0, width = 0, height = 0;  // logical position and size, when given
  std::string mappingId;  // RemoteDesktop v2: matches the EIS device region
};

enum class PortalResult {
  kOk,
  kNoToken,       // non-interactive without a saved grant
  kNeedsUser,     // non-interactive, and the portal wanted to ask the user
  kDenied,        // the user cancelled the dialog
  kUnavailable,   // no session bus, no portal, no RemoteDesktop/ScreenCast
  kFailed,
};
const char* PortalResultName(PortalResult r);

struct PortalOptions {
  std::string stateDir;
  bool interactive = false;
  int nonInteractiveTimeoutMs = 2500;
  int interactiveTimeoutMs = 120000;
  std::string parentWindow;  // "wayland:<handle>" / "x11:<xid>" or empty
  bool clipboard = true;
};

class PortalSession {
 public:
  // Opens the combined session (see above); nullptr on failure, with why.
  static std::unique_ptr<PortalSession> Open(const PortalOptions& options, PortalResult* result,
                                             std::string* error);
  ~PortalSession();
  PortalSession(const PortalSession&) = delete;
  PortalSession& operator=(const PortalSession&) = delete;

  // The PipeWire remote (owned by the session until taken).
  int TakePipeWireFd();
  const std::vector<PortalStream>& streams() const { return streams_; }
  uint32_t devices() const { return devices_; }  // granted input devices (bitmask)
  bool cursorMetadata() const { return cursorMetadata_; }
  bool clipboard() const { return clipboard_; }
  uint32_t remoteDesktopVersion() const { return remoteDesktopVersion_; }
  // The session bus connection and the session's object path (input and
  // clipboard calls on it).
  GDBusConnection* connection() const;
  const std::string& handle() const;
  // RemoteDesktop.ConnectToEIS (v2): an fd for libei, or -1 with why.
  int ConnectToEIS(std::string* error);
  // Ends the session (also on destruction).
  void Close();

 private:
  PortalSession() = default;
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::vector<PortalStream> streams_;
  uint32_t devices_ = 0, remoteDesktopVersion_ = 0;
  bool cursorMetadata_ = false, clipboard_ = false;
  int pipewireFd_ = -1;
};

// The user's grant from this desktop: an interactive open that saves the
// token and ends the session right away. kOk when granted.
PortalResult RequestPortalGrant(const PortalOptions& options, std::string* error);

}  // namespace shs
