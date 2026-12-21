// portal-token.json: atomic owner-only writes and strict reads; and the
// non-interactive rule (no saved grant: no portal call at all).
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <string>

#include "check.h"
#include "screen_host/portal_linux.h"
#include "test_util.h"

namespace {

using shs_test::TempDir;

const std::string kTok = "7c9e6679-7425-40de-944b-e07fc1f90ae7";

int CountEntries(const std::string& dir) {
  int n = 0;
  if (DIR* d = opendir(dir.c_str())) {
    while (dirent* e = readdir(d)) {
      if (std::string(e->d_name) != "." && std::string(e->d_name) != "..") ++n;
    }
    closedir(d);
  }
  return n;
}

TEST(PortalTokenRoundTripIsOwnerOnly) {
  TempDir tmp;
  CHECK(!shs::ReadPortalToken(tmp.path()));
  CHECK(shs::WritePortalToken(tmp.path(), kTok));
  const std::string file = tmp.path() + "/screen-host/portal-token.json";
  CHECK(shs_test::FileMode(tmp.path() + "/screen-host") == 0700);
  CHECK(shs_test::FileMode(file) == 0600);
  CHECK(shs_test::ReadFile(file) == "{\"v\":1,\"restoreToken\":\"" + kTok + "\"}");
  auto back = shs::ReadPortalToken(tmp.path());
  CHECK(back && *back == kTok);
  // A new token replaces the old one; no temp file is left behind.
  CHECK(shs::WritePortalToken(tmp.path(), "second-token"));
  back = shs::ReadPortalToken(tmp.path());
  CHECK(back && *back == "second-token");
  CHECK(CountEntries(tmp.path() + "/screen-host") == 1);
  shs::ClearPortalToken(tmp.path());
  CHECK(!shs::ReadPortalToken(tmp.path()));
  CHECK(!shs_test::Exists(file));
}

TEST(PortalTokenIgnoresUmask) {
  TempDir tmp;
  const mode_t old = umask(0);
  CHECK(shs::WritePortalToken(tmp.path(), kTok));
  umask(old);
  CHECK(shs_test::FileMode(tmp.path() + "/screen-host/portal-token.json") == 0600);
}

TEST(PortalTokenRefusesWhatIsNotPrivateOrWellFormed) {
  TempDir tmp;
  CHECK(shs::WritePortalToken(tmp.path(), kTok));
  const std::string file = tmp.path() + "/screen-host/portal-token.json";
  chmod(file.c_str(), 0644);
  CHECK(!shs::ReadPortalToken(tmp.path()));
  chmod(file.c_str(), 0600);
  CHECK(shs::ReadPortalToken(tmp.path()));
  // A symlink in its place.
  const std::string other = tmp.path() + "/other.json";
  CHECK(shs_test::WriteFile(other, "{\"v\":1,\"restoreToken\":\"" + kTok + "\"}", 0600));
  unlink(file.c_str());
  CHECK(symlink(other.c_str(), file.c_str()) == 0);
  CHECK(!shs::ReadPortalToken(tmp.path()));
  unlink(file.c_str());
  // Other shapes and token characters.
  for (const std::string& body : {std::string("{\"v\":2,\"restoreToken\":\"abc\"}"), std::string("{\"restoreToken\":\"abc\"}"),
                                  std::string("{\"v\":1,\"restoreToken\":\"a\\\"b\"}"),
                                  std::string("{\"v\":1,\"restoreToken\":\"\"}"), std::string("not json")}) {
    CHECK(shs_test::WriteFile(file, body, 0600));
    CHECK(!shs::ReadPortalToken(tmp.path()));
  }
  // The folder readable by others.
  CHECK(shs::WritePortalToken(tmp.path(), kTok));
  chmod((tmp.path() + "/screen-host").c_str(), 0755);
  CHECK(!shs::ReadPortalToken(tmp.path()));
  CHECK(!shs::WritePortalToken(tmp.path(), kTok));
}

TEST(PortalTokenCharacters) {
  CHECK(shs::ValidPortalToken(kTok));
  CHECK(shs::ValidPortalToken("abc_DEF.123"));
  CHECK(!shs::ValidPortalToken(""));
  CHECK(!shs::ValidPortalToken("a b"));
  CHECK(!shs::ValidPortalToken("a\"b"));
  CHECK(!shs::ValidPortalToken("a/b"));
  CHECK(!shs::ValidPortalToken(std::string(257, 'a')));
  TempDir tmp;
  CHECK(!shs::WritePortalToken(tmp.path(), "bad\"token"));
}

TEST(PortalWithoutAGrantNeverAsks) {
  TempDir tmp;
  shs::PortalOptions o;
  o.stateDir = tmp.path();
  o.interactive = false;
  shs::PortalResult r = shs::PortalResult::kOk;
  std::string error;
  const auto t0 = std::chrono::steady_clock::now();
  auto s = shs::PortalSession::Open(o, &r, &error);
  const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  CHECK(!s);
  CHECK(r == shs::PortalResult::kNoToken);
  CHECK(error == "portal grant needed on Linux desktop");
  CHECK(ms < 50);
}

}  // namespace
