// The screen host as the Hook App runs it on Linux (docs/screen-host.md):
// the ticket watcher and token gate, the loopback server while switched
// on, the portal grant, and <state>/screen-host/status.json rewritten
// atomically (0600) on every change. The app passes the Hook state
// directory (the CLI owns its path).
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "screen_host/desktop_state_linux.h"
#include "screen_host/encoder.h"
#include "screen_host/frame_source.h"
#include "screen_host/nal.h"
#include "screen_host/pipeline_linux.h"
#include "screen_host/portal_linux.h"
#include "screen_host/server_config.h"
#include "screen_host/session_deps.h"
#include "screen_host/ticket.h"
#include "screen_host/ticket_watcher_posix.h"

namespace shs {

class ScreenServer;

// The Hook state folder: an absolute --state-dir argument, else an
// absolute SHINPHONY_HOOK_STATE_DIR, else <home>/.shinphony-agent.
std::string ResolveStateDir(const std::vector<std::string>& args, const std::string& envStateDir,
                            const std::string& home);

// The user's switch as the app left it (<state>/screen-host/switch.json);
// off when never set or not private.
bool ReadSavedSwitch(const std::string& stateDir);

struct HostStatus {
  int64_t pid = 0;
  int64_t startedAtMs = 0;
  bool enabled = false, listening = false;
  int port = 0;
  bool screenPermission = false, inputPermission = false;  // the portal grant
  std::string desktop = "active";
  bool session = false;
};

class ScreenHost {
 public:
  struct Options {
    std::string stateDir;
    ServerConfig server;
    CodecPreference codec = CodecPreference::kAuto;
    EncoderKind encoder = EncoderKind::kAuto;
    // "active" or "locked". Empty: DesktopMonitor (logind's LockedHint and
    // the screen saver), or always active with synthetic or test frames
    // unless watchDesktop.
    std::function<std::string()> desktop;
    bool watchDesktop = false;
    DesktopMonitor::Options desktopWatch;  // the buses (tests)
    // Frames from a synthetic pattern instead of the portal (tests, CI,
    // headless checks); width 0 = the portal.
    int syntheticWidth = 0, syntheticHeight = 0, syntheticFps = 60;
    // Frames from here instead (tests); empty: synthetic or the portal.
    SourceFactory sources;
    // The session's input; empty: the portal's.
    InputConnectorFactory input;
    // Per session pipeline and input; empty = the Linux ones.
    SessionDepsFactory sessionDeps;
    // The UDP media socket for every ticket instead of the ticket's own
    // bindIp (screen_host_run --udp-bind, loopback tests); empty: the ticket's.
    UdpBinding udpOverride;
  };

  explicit ScreenHost(Options options);
  ~ScreenHost();
  ScreenHost(const ScreenHost&) = delete;
  ScreenHost& operator=(const ScreenHost&) = delete;

  // Applies the switch, then starts the ticket watcher (a ticket already
  // waiting is answered with the switch applied) and the status monitor;
  // false when the state folders cannot be made private.
  bool Start(bool enabled);
  void Stop();
  // The user's switch, remembered for the next start.
  void SetEnabled(bool enabled);
  bool enabled() const { return enabled_; }
  // The user's Allow on this desktop: the portal's dialog (interactive).
  PortalResult RequestGrant(const std::string& parentWindow, std::string* error);
  // Looks at the grant and the desktop again and rewrites status.json.
  void Refresh();
  int port();
  HostStatus Status();
  std::string StatusJson();

 private:
  void Apply(bool enabled, bool remember);
  std::optional<TicketAck> OnTicket(const Ticket& ticket);
  bool Granted();
  void WriteStatus();
  void MonitorLoop();
  // "active" or "locked" now (the option, else the monitor).
  std::string CurrentDesktop();

  Options options_;
  TokenGate gate_;
  std::unique_ptr<TicketWatcher> watcher_;
  std::unique_ptr<ScreenServer> server_;
  std::atomic<bool> enabled_{false};
  std::atomic<bool> session_{false};
  std::atomic<bool> inputBlocked_{false};  // the running session's input is blocked
  std::unique_ptr<DesktopMonitor> desktopMonitor_;
  std::mutex mu_;
  std::string desktop_ = "active";
  std::string lastStatus_;
  int64_t startedAtMs_ = 0;
  std::thread monitor_;
  std::mutex stopMu_;
  std::condition_variable stopCv_;
  bool stopping_ = false;
};

}  // namespace shs

// C API for the Hook App's Linux runner (UTF-8 state directory).
extern "C" {
typedef struct shs_host shs_host;
// Starts with the switch as the user left it (enabled 0/1).
shs_host* shs_host_create(const char* state_dir, int enabled);
int shs_host_set_enabled(shs_host* host, int enabled);  // 1 when listening (or off as asked)
int shs_host_port(shs_host* host);
// The portal's dialog for the user's Allow (blocks until answered, up to
// two minutes); 1 when granted.
int shs_host_request_grant(shs_host* host, const char* parent_window);
void shs_host_refresh(shs_host* host);
// status.json into buf (NUL-terminated, truncated to size); the full length.
int shs_host_status(shs_host* host, char* buf, int size);
void shs_host_destroy(shs_host* host);
}
