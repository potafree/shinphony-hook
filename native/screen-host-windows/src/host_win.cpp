#include "screen_host/host_win.h"

#include <windows.h>

#include <cstdio>

#include "screen_host/clock.h"
#include "screen_host/server_win.h"
#include "screen_host/pipeline_win.h"
#include "screen_host/win_acl.h"

namespace shs {

namespace {

bool IsAbsoluteWindowsPath(const std::wstring& p) {
  const bool drive = p.size() >= 3 && iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/');
  const bool unc = p.size() >= 3 && p[0] == L'\\' && p[1] == L'\\';
  return drive || unc;
}

std::wstring Widen(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

}  // namespace

std::wstring ResolveStateDir(const std::vector<std::string>& args, const std::wstring& envStateDir,
                             const std::wstring& home) {
  for (size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == "--state-dir") {
      const std::wstring v = Widen(args[i + 1]);
      if (IsAbsoluteWindowsPath(v)) return v;
    }
  }
  if (IsAbsoluteWindowsPath(envStateDir)) return envStateDir;
  if (home.empty()) return {};
  return home + L"\\.shinphony-agent";
}

bool ReadSavedSwitch(const std::wstring& stateDir) {
  const std::wstring path = stateDir + L"\\screen-host\\switch.json";
  if (!IsPrivateObject(path, false)) return false;
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  char buf[256] = {};
  DWORD n = 0;
  ReadFile(h, buf, sizeof buf - 1, &n, nullptr);
  CloseHandle(h);
  const std::string body(buf, n);
  return body.find("\"enabled\":true") != std::string::npos && body.find("\"v\":1") != std::string::npos;
}

std::string ConsoleDesktopName() {
  return CurrentDesktopState() == DesktopState::kActive ? "active" : "locked";
}

namespace {

int64_t ProcessStartMs() {
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
  ULARGE_INTEGER v;
  v.LowPart = created.dwLowDateTime;
  v.HighPart = created.dwHighDateTime;
  // FILETIME (100 ns since 1601) -> unix ms.
  return static_cast<int64_t>(v.QuadPart / 10'000) - 11'644'473'600'000LL;
}

bool WriteAtomic(const std::wstring& dir, const std::wstring& name, const std::string& content) {
  const std::wstring tmp = dir + L"\\." + name + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
  DeleteFileW(tmp.c_str());
  if (!WritePrivateFile(tmp, content)) return false;
  if (!MoveFileExW(tmp.c_str(), (dir + L"\\" + name).c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp.c_str());
    return false;
  }
  return true;
}

}  // namespace

ScreenHost::ScreenHost(Options options) : options_(std::move(options)) {
  startedAtMs_ = ProcessStartMs();
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
}

ScreenHost::~ScreenHost() {
  Stop();
  WSACleanup();
}

bool ScreenHost::Start(bool enabled) {
  if (watcher_) return true;
  desktop_ = options_.desktop();
  Apply(enabled, false);
  watcher_ = std::make_unique<TicketWatcher>(options_.stateDir, [this](const Ticket& t) { return OnTicket(t); });
  if (!watcher_->Start()) {
    watcher_.reset();
    return false;
  }
  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  monitor_ = std::thread([this] { MonitorLoop(); });
  WriteStatus();
  return true;
}

void ScreenHost::Stop() {
  Apply(false, false);  // the app stops; the user's switch stays as it was
  if (monitor_.joinable()) {
    SetEvent(stopEvent_);
    monitor_.join();
  }
  if (stopEvent_) {
    CloseHandle(stopEvent_);
    stopEvent_ = nullptr;
  }
  if (watcher_) {
    watcher_->Stop();
    watcher_.reset();
  }
}

void ScreenHost::SetEnabled(bool enabled) { Apply(enabled, true); }

void ScreenHost::Apply(bool enabled, bool remember) {
  if (remember) {
    CreatePrivateDirectory(options_.stateDir);
    CreatePrivateDirectory(options_.stateDir + L"\\screen-host");
    WriteAtomic(options_.stateDir + L"\\screen-host", L"switch.json",
                enabled ? "{\"v\":1,\"enabled\":true}" : "{\"v\":1,\"enabled\":false}");
  }
  std::unique_ptr<ScreenServer> stopping;
  {
    std::lock_guard<std::mutex> lock(mu_);
    enabled_ = enabled;
    if (enabled && !server_) {
      server_ = std::make_unique<ScreenServer>(
          options_.server, &gate_, options_.sessionDeps ? options_.sessionDeps : WindowsSessionDeps(options_.codec),
          [this] {
            std::lock_guard<std::mutex> l(mu_);
            return desktop_ == "active" ? DesktopState::kActive : CurrentDesktopState();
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

std::optional<TicketAck> ScreenHost::OnTicket(const Ticket& ticket) {
  // A nonce seen before gets no answer, whatever the first answer was.
  if (!gate_.NoteNonce(ticket.nonce)) return std::nullopt;
  std::lock_guard<std::mutex> lock(mu_);
  if (!enabled_ || !server_) return TicketAck::kHostOff;
  if (options_.desktop() != "active") return TicketAck::kLocked;
  gate_.ArmToken(ticket.token, NowMicros(), options_.udpOverride.enabled() ? options_.udpOverride : ticket.udp);
  return TicketAck::kOk;
}

int ScreenHost::port() {
  std::lock_guard<std::mutex> lock(mu_);
  return server_ ? server_->port() : 0;
}

HostStatus ScreenHost::Status() {
  std::lock_guard<std::mutex> lock(mu_);
  HostStatus s;
  s.pid = GetCurrentProcessId();
  s.startedAtMs = startedAtMs_;
  s.enabled = enabled_;
  s.listening = server_ != nullptr && server_->port() != 0;
  s.port = s.listening ? server_->port() : 0;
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
  WriteAtomic(options_.stateDir + L"\\screen-host", L"status.json", json);
}

void ScreenHost::MonitorLoop() {
  // The lock screen and secure desktops: Windows has no event for a user
  // process that is cheaper than looking once a second.
  while (WaitForSingleObject(stopEvent_, 1000) == WAIT_TIMEOUT) {
    const std::string now = options_.desktop();
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (now != desktop_) {
        desktop_ = now;
        changed = true;
      }
    }
    if (changed) WriteStatus();
  }
}

}  // namespace shs

struct shs_host {
  std::unique_ptr<shs::ScreenHost> host;
};

extern "C" {

shs_host* shs_host_create(const wchar_t* state_dir, int enabled) {
  if (!state_dir) return nullptr;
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

int shs_host_status(shs_host* h, char* buf, int size) {
  if (!h) return 0;
  const std::string s = h->host->StatusJson();
  if (buf && size > 0) {
    const int n = static_cast<int>(std::min<size_t>(s.size(), static_cast<size_t>(size - 1)));
    memcpy(buf, s.data(), static_cast<size_t>(n));
    buf[n] = '\0';
  }
  return static_cast<int>(s.size());
}

void shs_host_destroy(shs_host* h) { delete h; }

}  // extern "C"
