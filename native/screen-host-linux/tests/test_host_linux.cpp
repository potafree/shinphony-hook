// ScreenHost end to end in temporary state folders: tickets and acks,
// status.json, the switch, and a real session (synthetic frames, OpenH264)
// driven by screen_e2e_probe's client on loopback ports 47390-47399.
#include <unistd.h>

#include <chrono>
#include <string>
#include <thread>

#include "check.h"
#include "e2e_probe.h"
#include "screen_host/host_linux.h"
#include "screen_host/posix_fs.h"
#include "test_util.h"

namespace {

using shs_test::TempDir;

shs::ScreenHost::Options HostOptions(const std::string& dir, bool synthetic) {
  shs::ScreenHost::Options o;
  o.stateDir = dir;
  o.server.firstPort = 47390;
  o.server.lastPort = 47399;
  o.encoder = shs::EncoderKind::kOpenH264;
  o.desktop = [] { return std::string("active"); };  // not the machine's own logind
  if (synthetic) {
    o.syntheticWidth = 640;
    o.syntheticHeight = 360;
    o.syntheticFps = 30;
  }
  return o;
}

// Writes a ticket as the CLI does and waits for the host's ack.
std::string Arm(const std::string& stateDir, const std::string& token, const std::string& nonce) {
  const std::string dir = stateDir + "/screen-host/tickets";
  shs::posixfs::WritePrivateFileAtomic(dir, nonce + ".json",
                                       "{\"v\":1,\"token\":\"" + token + "\",\"nonce\":\"" + nonce + "\"}");
  const std::string ack = dir + "/" + nonce + ".ack";
  for (int i = 0; i < 300 && !shs_test::Exists(ack); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  return shs_test::ReadFile(ack);
}

std::string Status(const std::string& dir) { return shs_test::ReadFile(dir + "/screen-host/status.json"); }

TEST(HostSessionEndToEnd) {
  TempDir tmp;
  shs::ScreenHost host(HostOptions(tmp.path(), true));
  CHECK(host.Start(true));
  CHECK(host.port() >= 47390 && host.port() <= 47399);
  const std::string status = Status(tmp.path());
  CHECK(status.find("\"listening\":true") != std::string::npos);
  CHECK(status.find("\"permissions\":{\"screen\":true,\"input\":true}") != std::string::npos);
  CHECK(shs_test::FileMode(tmp.path() + "/screen-host/status.json") == 0600);

  const std::string token(64, '7');
  CHECK(Arm(tmp.path(), token, "00000000000000a1") == shs::AckJson(shs::TicketAck::kOk));
  shs::probe::Options po;
  po.port = host.port();
  po.token = token;
  po.seconds = 1.5;
  po.maxWidth = 640;
  po.maxHeight = 360;
  po.keyframeAt = 0.8;
  po.regions = {{0.5, 0, 0, 320, 180}};
  const shs::probe::Result r = shs::probe::Run(po);
  std::printf("%s\n", shs::probe::ToJson(r).c_str());
  CHECK(r.ok);
  CHECK(r.width == 640 && r.height == 360 && r.codec == 2);
  CHECK(r.frames >= 10);
  CHECK(r.keyframes >= 2);
  CHECK(r.clock == "shared");
  CHECK(r.regions.size() == 1 && r.regions[0].regionMs >= 0);
  // The token was used up: a second client with it is refused.
  shs::probe::Options again = po;
  again.seconds = 0.3;
  CHECK(!shs::probe::Run(again).ok);
  host.Stop();
  CHECK(Status(tmp.path()).find("\"listening\":false") != std::string::npos);
}

TEST(HostWithoutAPortalGrantSaysPermissionMissing) {
  TempDir tmp;
  shs::ScreenHost host(HostOptions(tmp.path(), false));
  CHECK(host.Start(true));
  CHECK(Status(tmp.path()).find("\"permissions\":{\"screen\":false,\"input\":false}") != std::string::npos);
  CHECK(Arm(tmp.path(), std::string(64, '8'), "00000000000000a2") == shs::AckJson(shs::TicketAck::kPermissionMissing));
  // With a saved grant the ticket is armed (the portal is asked only when
  // the client connects).
  CHECK(shs::WritePortalToken(tmp.path(), "granted-token"));
  host.Refresh();
  CHECK(Status(tmp.path()).find("\"permissions\":{\"screen\":true,\"input\":true}") != std::string::npos);
  CHECK(Arm(tmp.path(), std::string(64, '9'), "00000000000000a3") == shs::AckJson(shs::TicketAck::kOk));
  host.Stop();
}

TEST(HostSwitchAndOffAcks) {
  TempDir tmp;
  {
    shs::ScreenHost host(HostOptions(tmp.path(), true));
    CHECK(host.Start(false));
    CHECK(host.port() == 0);
    CHECK(Arm(tmp.path(), std::string(64, 'a'), "00000000000000b1") == shs::AckJson(shs::TicketAck::kHostOff));
    // A nonce seen before gets no answer.
    unlink((tmp.path() + "/screen-host/tickets/00000000000000b1.ack").c_str());
    CHECK(Arm(tmp.path(), std::string(64, 'a'), "00000000000000b1").empty());
    host.SetEnabled(true);
    CHECK(host.port() != 0);
    CHECK(shs::ReadSavedSwitch(tmp.path()));
    CHECK(shs_test::FileMode(tmp.path() + "/screen-host/switch.json") == 0600);
    host.SetEnabled(false);
    CHECK(!shs::ReadSavedSwitch(tmp.path()));
    host.Stop();
  }
  // The C API.
  shs_host* h = shs_host_create(tmp.path().c_str(), 0);
  CHECK(h != nullptr);
  char buf[512];
  CHECK(shs_host_status(h, buf, sizeof buf) > 0);
  CHECK(std::string(buf).find("\"enabled\":false") != std::string::npos);
  shs_host_destroy(h);
  CHECK(shs_host_create("relative/path", 0) == nullptr);
}

TEST(StateDirResolution) {
  CHECK(shs::ResolveStateDir({"app", "--state-dir", "/x/y"}, "/env", "/home/me") == "/x/y");
  CHECK(shs::ResolveStateDir({"app", "--state-dir", "rel"}, "/env", "/home/me") == "/env");
  CHECK(shs::ResolveStateDir({"app"}, "rel", "/home/me") == "/home/me/.shinphony-agent");
  CHECK(shs::ResolveStateDir({"app"}, "", "").empty());
}

}  // namespace
