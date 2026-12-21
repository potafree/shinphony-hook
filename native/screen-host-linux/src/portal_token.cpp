#include <sys/stat.h>
#include <unistd.h>

#include "screen_host/portal_linux.h"
#include "screen_host/posix_fs.h"

namespace shs {

namespace {

constexpr const char* kFile = "portal-token.json";

std::string HostDir(const std::string& stateDir) { return stateDir + "/screen-host"; }

}  // namespace

bool ValidPortalToken(const std::string& t) {
  if (t.empty() || t.size() > 256) return false;
  for (char c : t) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                    c == '_' || c == '.';
    if (!ok) return false;
  }
  return true;
}

std::optional<std::string> ReadPortalToken(const std::string& stateDir) {
  if (!posixfs::IsPrivateDir(HostDir(stateDir))) return std::nullopt;
  const auto body = posixfs::ReadPrivateFile(HostDir(stateDir) + "/" + kFile, 1024);
  if (!body) return std::nullopt;
  // Exactly the shape this file writes.
  const std::string prefix = "{\"v\":1,\"restoreToken\":\"";
  const std::string suffix = "\"}";
  if (body->size() <= prefix.size() + suffix.size() || body->compare(0, prefix.size(), prefix) != 0) {
    return std::nullopt;
  }
  std::string rest = body->substr(prefix.size());
  while (!rest.empty() && (rest.back() == '\n' || rest.back() == ' ')) rest.pop_back();
  if (rest.size() <= suffix.size() || rest.compare(rest.size() - suffix.size(), suffix.size(), suffix) != 0) {
    return std::nullopt;
  }
  std::string token = rest.substr(0, rest.size() - suffix.size());
  if (!ValidPortalToken(token)) return std::nullopt;
  return token;
}

bool WritePortalToken(const std::string& stateDir, const std::string& token) {
  if (!ValidPortalToken(token)) return false;
  // The state folder belongs to the CLI (made 0700 when missing); its
  // screen-host folder must be ours and private.
  mkdir(stateDir.c_str(), 0700);
  if (!posixfs::MakePrivateDir(HostDir(stateDir))) return false;
  return posixfs::WritePrivateFileAtomic(HostDir(stateDir), kFile, "{\"v\":1,\"restoreToken\":\"" + token + "\"}");
}

void ClearPortalToken(const std::string& stateDir) {
  if (!posixfs::IsPrivateDir(HostDir(stateDir))) return;
  unlink((HostDir(stateDir) + "/" + kFile).c_str());
}

const char* PortalResultName(PortalResult r) {
  switch (r) {
    case PortalResult::kOk:
      return "ok";
    case PortalResult::kNoToken:
      return "no-token";
    case PortalResult::kNeedsUser:
      return "needs-user";
    case PortalResult::kDenied:
      return "denied";
    case PortalResult::kUnavailable:
      return "unavailable";
    case PortalResult::kFailed:
    default:
      return "failed";
  }
}

}  // namespace shs
