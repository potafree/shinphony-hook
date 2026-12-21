// Not written yet: no token is kept.
#include "screen_host/portal_linux.h"

namespace shs {

std::optional<std::string> ReadPortalToken(const std::string&) { return std::nullopt; }
bool WritePortalToken(const std::string&, const std::string&) { return false; }
void ClearPortalToken(const std::string&) {}
bool ValidPortalToken(const std::string&) { return false; }
const char* PortalResultName(PortalResult) { return "failed"; }

}  // namespace shs
