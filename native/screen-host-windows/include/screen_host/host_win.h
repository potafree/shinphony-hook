// The screen host as the Hook App runs it (docs/screen-host.md): the ticket
// watcher and token gate, the loopback server while switched on, and
// <state>\screen-host\status.json rewritten atomically on every change.
// The app passes the Hook state directory (the CLI owns its path).
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "screen_host/nal.h"
#include "screen_host/server_config.h"
#include "screen_host/session_deps.h"
#include "screen_host/ticket.h"
#include "screen_host/ticket.h"

namespace shs {

class ScreenServer;

// active, or locked when the input desktop is not this user's (lock screen,
// UAC or another secure desktop).
std::string ConsoleDesktopName();

// The Hook state folder for the app: an absolute --state-dir argument (the
// CLI passes its own when it starts the app), else an absolute
// SHINPHONY_HOOK_STATE_DIR, else <home>\.shinphony-agent (the CLI's default).
// args are UTF-8, as the Flutter runner gets them.
std::wstring ResolveStateDir(const std::vector<std::string>& args, const std::wstring& envStateDir,
                             const std::wstring& home);

// The user's switch as the app left it (<state>\screen-host\switch.json);
// off when never set or not private.
bool ReadSavedSwitch(const std::wstring& stateDir);

struct HostStatus {
  int64_t pid = 0;
  int64_t startedAtMs = 0;
  bool enabled = false, listening = false;
  int port = 0;
  bool screenPermission = true, inputPermission = true;  // Windows needs no grants
  std::string desktop = "active";
  bool session = false;  // an authenticated client session is open
};

class ScreenHost {
 public:
  struct Options {
    std::wstring stateDir;
    ServerConfig server;
    CodecPreference codec = CodecPreference::kAuto;
    // "active" or "locked"; tests replace it (an SSH session has no input desktop).
    std::function<std::string()> desktop = ConsoleDesktopName;
    // Per session pipeline and input; empty = the Windows ones (tests replace it).
    SessionDepsFactory sessionDeps;
    // The UDP media socket for every ticket instead of the ticket's own
    // bindIp (screen_host_run --udp-bind, loopback tests); empty: the ticket's.
    UdpBinding udpOverride;
  };

  explicit ScreenHost(Options options);
  ~ScreenHost();
  ScreenHost(const ScreenHost&) = delete;
  ScreenHost& operator=(const ScreenHost&) = delete;

  // Applies the user's saved switch, then starts the ticket watcher (a
  // ticket already waiting is answered with the switch applied) and the
  // desktop monitor; false when the state folders cannot be made private.
  bool Start(bool enabled);
  void Stop();
  // The user's switch: on starts the listener, off stops it (and a session);
  // remembered for the next start (ReadSavedSwitch).
  void SetEnabled(bool enabled);
  bool enabled() const { return enabled_; }
  int port();
  HostStatus Status();
  std::string StatusJson();

 private:
  void Apply(bool enabled, bool remember);
  std::optional<TicketAck> OnTicket(const Ticket& ticket);
  void WriteStatus();
  void MonitorLoop();

  Options options_;
  TokenGate gate_;
  std::unique_ptr<TicketWatcher> watcher_;
  std::unique_ptr<ScreenServer> server_;
  std::atomic<bool> enabled_{false};
  std::atomic<bool> session_{false};
  std::mutex mu_;
  std::string desktop_ = "active";
  std::string lastStatus_;
  int64_t startedAtMs_ = 0;
  std::thread monitor_;
  void* stopEvent_ = nullptr;
};

}  // namespace shs

// C API for the Hook App runner (UTF-16 state directory).
extern "C" {
typedef struct shs_host shs_host;
// Starts with the switch as the user left it (enabled 0/1).
shs_host* shs_host_create(const wchar_t* state_dir, int enabled);
int shs_host_set_enabled(shs_host* host, int enabled);  // 1 when listening (or off as asked)
int shs_host_port(shs_host* host);
// Writes the status JSON (UTF-8, NUL-terminated) into buf; returns its length.
int shs_host_status(shs_host* host, char* buf, int size);
void shs_host_destroy(shs_host* host);
}
