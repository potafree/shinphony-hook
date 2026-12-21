// Not written yet: no portal session.
#include "screen_host/portal_linux.h"

namespace shs {

struct PortalSession::Impl {};

std::unique_ptr<PortalSession> PortalSession::Open(const PortalOptions&, PortalResult* result, std::string* error) {
  if (result) *result = PortalResult::kFailed;
  if (error) *error = "not written yet";
  return nullptr;
}
PortalSession::~PortalSession() = default;
void PortalSession::Close() {}
int PortalSession::TakePipeWireFd() { return -1; }
PortalResult RequestPortalGrant(const PortalOptions&, std::string* error) {
  if (error) *error = "not written yet";
  return PortalResult::kFailed;
}

}  // namespace shs
