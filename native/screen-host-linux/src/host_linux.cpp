#include "screen_host/host_linux.h"

#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#include "screen_host/clock.h"
#include "screen_host/pipeline_linux.h"
#include "screen_host/posix_fs.h"
#include "screen_host/server_posix.h"

namespace shs {

std::string ResolveStateDir(const std::vector<std::string>& args, const std::string& envStateDir,
                            const std::string& home) {
  for (size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == "--state-dir" && !args[i + 1].empty() && args[i + 1][0] == '/') return args[i + 1];
  }
  if (!envStateDir.empty() && envStateDir[0] == '/') return envStateDir;
  if (home.empty() || home[0] != '/') return {};
  return home + "/.shinphony-agent";
}

bool ReadSavedSwitch(const std::string& stateDir) {
  const std::string dir = stateDir + "/screen-host";
  if (!posixfs::IsPrivateDir(dir)) return false;
  const auto body = posixfs::ReadPrivateFile(dir + "/switch.json", 256);
  if (!body) return false;
  return body->find("\"enabled\":true") != std::string::npos && body->find("\"v\":1") != std::string::npos;
}

namespace {

// When this process started (unix ms): /proc/self/stat's start time after
// boot plus the boot time, so the CLI can tell a reused pid apart.
int64_t ProcessStartMs() {
  std::ifstream stat("/proc/self/stat");
  std::string line;
  std::getline(stat, line);
  const size_t close = line.rfind(')');
  long long ticks = -1;
  if (close != std::string::npos) {
    std::istringstream rest(line.substr(close + 2));
    std::string field;
    // Fields after the command: state is 3; starttime is 22.
    for (int i = 3; i <= 22 && rest >> field; ++i) {
      if (i == 22) ticks = std::atoll(field.c_str());
    }
  }
  long long btime = -1;
  std::ifstream ps("/proc/stat");
  for (std::string l; std::getline(ps, l);) {
    if (l.rfind("btime ", 0) == 0) btime = std::atoll(l.c_str() + 6);
  }
  const long hz = sysconf(_SC_CLK_TCK);
  if (ticks >= 0 && btime > 0 && hz > 0) return btime * 1000 + ticks * 1000 / hz;
  timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1'000'000;
}

}  // namespace

ScreenHost::ScreenHost(Options options) : options_(std::move(options)) { startedAtMs_ = ProcessStartMs(); }

ScreenHost::~ScreenHost() { Stop(); }

std::string ScreenHost::CurrentDesktop() {
  if (options_.desktop) return options_.desktop();
  if (desktopMonitor_) return desktopMonitor_->state() == DesktopState::kActive ? "active" : "locked";
  return "active";
}

bool ScreenHost::Start(bool enabled) {
  if (watcher_) return true;
  const bool testFrames = options_.syntheticWidth > 0 || options_.sources || options_.sessionDeps;
  if (!options_.desktop && (options_.watchDesktop || !testFrames)) {
    desktopMonitor_ = DesktopMonitor::Start(options_.desktopWatch, [this](DesktopState d) {
      {
        std::lock_guard<std::mutex> lock(mu_);
        desktop_ = d == DesktopState::kActive ? "active" : "locked";
      }
      if (watcher_) WriteStatus();
    });
  }
  desktop_ = CurrentDesktop();
  Apply(enabled, false);
  watcher_ = std::make_unique<TicketWatcher>(options_.stateDir, [this](const Ticket& t) { return OnTicket(t); });
  if (!watcher_->Start()) {
    watcher_.reset();
    Apply(false, false);
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(stopMu_);
    stopping_ = false;
  }
  monitor_ = std::thread([this] { MonitorLoop(); });
  WriteStatus();
  return true;
}

void ScreenHost::Stop() {
  Apply(false, false);  // the app stops; the user's switch stays as it was
  if (monitor_.joinable()) {
    {
      std::lock_guard<std::mutex> lock(stopMu_);
      stopping_ = true;
    }
    stopCv_.notify_all();
    monitor_.join();
  }
  if (watcher_) {
    watcher_->Stop();
    watcher_.reset();
  }
  desktopMonitor_.reset();
}

void ScreenHost::SetEnabled(bool enabled) { Apply(enabled, true); }

void ScreenHost::Apply(bool enabled, bool remember) {
  if (remember) {
    mkdir(options_.stateDir.c_str(), 0700);
    if (posixfs::MakePrivateDir(options_.stateDir + "/screen-host")) {
      posixfs::WritePrivateFileAtomic(options_.stateDir + "/screen-host", "switch.json",
                                      enabled ? "{\"v\":1,\"enabled\":true}" : "{\"v\":1,\"enabled\":false}");
    }
  }
  std::unique_ptr<ScreenServer> stopping;
  {
    std::lock_guard<std::mutex> lock(mu_);
    enabled_ = enabled;
    if (enabled && !server_) {
      SessionDepsFactory deps = options_.sessionDeps;
      if (!deps) {
        LinuxSessionOptions so;
        so.sources = options_.sources ? options_.sources
                     : options_.syntheticWidth > 0
                         ? SyntheticSources(options_.syntheticWidth, options_.syntheticHeight, options_.syntheticFps)
                         : PortalSources(options_.stateDir, [this](PortalResult) { WriteStatus(); });
        so.encoder = options_.encoder;
        so.codec = options_.codec;
        so.desktop = [this] { return CurrentDesktop() == "active" ? DesktopState::kActive : DesktopState::kLocked; };
        so.input = options_.input;
        so.inputBlocked = [this](bool blocked) {
          inputBlocked_ = blocked;
          WriteStatus();
        };
        deps = LinuxSessionDeps(std::move(so));
      }
      server_ = std::make_unique<ScreenServer>(
          options_.server, &gate_, deps,
          [this] {
            std::lock_guard<std::mutex> l(mu_);
            return desktop_ == "active" ? DesktopState::kActive : DesktopState::kLocked;
          },
          [this](DesktopState d) {
            {
              std::lock_guard<std::mutex> l(mu_);
              desktop_ = d == DesktopState::kActive ? "active" : "locked";
            }
            WriteStatus();
          });
      server_->SetSessionChanged([this](bool open) {
        session_ = open;
        if (!open) inputBlocked_ = false;
        WriteStatus();
      });
      if (!server_->Start()) server_.reset();
    } else if (!enabled && server_) {
      stopping = std::move(server_);
    }
  }
  // Outside the lock: a session's desktop callback takes it while it ends.
  if (stopping) stopping->Stop();
  if (watcher_) WriteStatus();
}

bool ScreenHost::Granted() {
  return options_.syntheticWidth > 0 || options_.sources || options_.sessionDeps ||
         ReadPortalToken(options_.stateDir).has_value();
}

std::optional<TicketAck> ScreenHost::OnTicket(const Ticket& ticket) {
  // A nonce seen before gets no answer, whatever the first answer was.
  if (!gate_.NoteNonce(ticket.nonce)) return std::nullopt;
  if (!Granted()) {
    std::lock_guard<std::mutex> lock(mu_);
    // Never a dialog for a client: the user grants on this desktop.
    if (!enabled_ || !server_) return TicketAck::kHostOff;
    return TicketAck::kPermissionMissing;
  }
  std::lock_guard<std::mutex> lock(mu_);
  if (!enabled_ || !server_) return TicketAck::kHostOff;
  if (CurrentDesktop() != "active") return TicketAck::kLocked;
  gate_.ArmToken(ticket.token, NowMicros(), options_.udpOverride.enabled() ? options_.udpOverride : ticket.udp);
  return TicketAck::kOk;
}

PortalResult ScreenHost::RequestGrant(const std::string& parentWindow, std::string* error) {
  PortalOptions o;
  o.stateDir = options_.stateDir;
  o.parentWindow = parentWindow;
  const PortalResult r = RequestPortalGrant(o, error);
  WriteStatus();
  return r;
}

void ScreenHost::Refresh() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    desktop_ = CurrentDesktop();
  }
  WriteStatus();
}

int ScreenHost::port() {
  std::lock_guard<std::mutex> lock(mu_);
  return server_ ? server_->port() : 0;
}

HostStatus ScreenHost::Status() {
  const bool granted = Granted();
  std::lock_guard<std::mutex> lock(mu_);
  HostStatus s;
  s.pid = getpid();
  s.startedAtMs = startedAtMs_;
  s.enabled = enabled_;
  s.listening = server_ != nullptr && server_->port() != 0;
  s.port = s.listening ? server_->port() : 0;
  s.screenPermission = granted;
  s.inputPermission = granted && !inputBlocked_;
  s.desktop = desktop_;
  s.session = session_;
  return s;
}

std::string ScreenHost::StatusJson() {
  const HostStatus s = Status();
  char buf[512];
  std::snprintf(buf, sizeof buf,
                "{\"v\":1,\"udp\":1,\"pid\":%lld,\"startedAt\":%lld,\"enabled\":%s,\"listening\":%s,\"port\":%d,"
                "\"permissions\":{\"screen\":%s,\"input\":%s},\"desktop\":\"%s\",\"session\":%s}",
                static_cast<long long>(s.pid), static_cast<long long>(s.startedAtMs), s.enabled ? "true" : "false",
                s.listening ? "true" : "false", s.port, s.screenPermission ? "true" : "false",
                s.inputPermission ? "true" : "false", s.desktop.c_str(), s.session ? "true" : "false");
  return buf;
}

void ScreenHost::WriteStatus() {
  const std::string json = StatusJson();
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (json == lastStatus_) return;
    lastStatus_ = json;
  }
  posixfs::WritePrivateFileAtomic(options_.stateDir + "/screen-host", "status.json", json);
}

void ScreenHost::MonitorLoop() {
  // The desktop and the grant (a revoked token) once a second.
  std::unique_lock<std::mutex> lock(stopMu_);
  while (!stopCv_.wait_for(lock, std::chrono::seconds(1), [&] { return stopping_; })) {
    lock.unlock();
    Refresh();
    lock.lock();
  }
}

}  // namespace shs

struct shs_host {
  std::unique_ptr<shs::ScreenHost> host;
};

extern "C" {

shs_host* shs_host_create(const char* state_dir, int enabled) {
  if (!state_dir || state_dir[0] != '/') return nullptr;
  auto* h = new shs_host;
  shs::ScreenHost::Options o;
  o.stateDir = state_dir;
  h->host = std::make_unique<shs::ScreenHost>(std::move(o));
  if (!h->host->Start(enabled != 0)) {
    delete h;
    return nullptr;
  }
  return h;
}

int shs_host_set_enabled(shs_host* h, int enabled) {
  if (!h) return 0;
  h->host->SetEnabled(enabled != 0);
  return enabled ? (h->host->port() != 0 ? 1 : 0) : 1;
}

int shs_host_port(shs_host* h) { return h ? h->host->port() : 0; }

int shs_host_request_grant(shs_host* h, const char* parent_window) {
  if (!h) return 0;
  std::string error;
  return h->host->RequestGrant(parent_window ? parent_window : "", &error) == shs::PortalResult::kOk ? 1 : 0;
}

void shs_host_refresh(shs_host* h) {
  if (h) h->host->Refresh();
}

int shs_host_status(shs_host* h, char* buf, int size) {
  if (!h) return 0;
  const std::string s = h->host->StatusJson();
  if (buf && size > 0) {
    const int n = static_cast<int>(std::min<size_t>(s.size(), static_cast<size_t>(size - 1)));
    std::memcpy(buf, s.data(), static_cast<size_t>(n));
    buf[n] = '\0';
  }
  return static_cast<int>(s.size());
}

void shs_host_destroy(shs_host* h) { delete h; }

}  // extern "C"
