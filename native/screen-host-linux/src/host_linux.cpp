// Not written yet: the host does not start.
#include "screen_host/host_linux.h"

#include "screen_host/server_posix.h"

namespace shs {

std::string ResolveStateDir(const std::vector<std::string>&, const std::string&, const std::string&) { return {}; }
bool ReadSavedSwitch(const std::string&) { return false; }

ScreenHost::ScreenHost(Options options) : options_(std::move(options)) {}
ScreenHost::~ScreenHost() = default;
bool ScreenHost::Start(bool) { return false; }
void ScreenHost::Stop() {}
void ScreenHost::SetEnabled(bool) {}
PortalResult ScreenHost::RequestGrant(const std::string&, std::string*) { return PortalResult::kFailed; }
void ScreenHost::Refresh() {}
int ScreenHost::port() { return 0; }
HostStatus ScreenHost::Status() { return {}; }
std::string ScreenHost::StatusJson() { return "{}"; }

}  // namespace shs

extern "C" {

shs_host* shs_host_create(const char*, int) { return nullptr; }
int shs_host_set_enabled(shs_host*, int) { return 0; }
int shs_host_port(shs_host*) { return 0; }
int shs_host_request_grant(shs_host*, const char*) { return 0; }
void shs_host_refresh(shs_host*) {}
int shs_host_status(shs_host*, char* buf, int size) {
  if (buf && size > 0) buf[0] = '\0';
  return 0;
}
void shs_host_destroy(shs_host*) {}

}  // extern "C"
