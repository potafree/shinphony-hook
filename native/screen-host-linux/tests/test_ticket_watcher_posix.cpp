// The POSIX ticket watcher in temporary state folders: owner-only checks
// (mode, owner, links, symlinks) on the folders and the tickets, acks,
// sweeping, and change notification.
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "screen_host/posix_fs.h"
#include "screen_host/ticket_watcher_posix.h"
#include "test_util.h"

namespace {

using shs_test::TempDir;

const std::string kNonce = "0123456789abcdef";
const std::string kToken(64, 'a');

std::string TicketJson(const std::string& nonce) {
  return "{\"v\":1,\"token\":\"" + kToken + "\",\"nonce\":\"" + nonce + "\"}";
}

struct Recorder {
  std::mutex mu;
  std::vector<shs::Ticket> seen;
  shs::TicketWatcher::Handler handler() {
    return [this](const shs::Ticket& t) -> std::optional<shs::TicketAck> {
      std::lock_guard<std::mutex> lock(mu);
      seen.push_back(t);
      return shs::TicketAck::kOk;
    };
  }
  size_t count() {
    std::lock_guard<std::mutex> lock(mu);
    return seen.size();
  }
};

TEST(TicketWatcherMakesOwnerOnlyFolders) {
  TempDir tmp;
  Recorder rec;
  shs::TicketWatcher w(tmp.path(), rec.handler());
  CHECK(w.Start());
  CHECK(shs_test::FileMode(tmp.path() + "/screen-host") == 0700);
  CHECK(shs_test::FileMode(tmp.path() + "/screen-host/tickets") == 0700);
  CHECK(w.directory() == tmp.path() + "/screen-host/tickets");
  w.Stop();
}

TEST(TicketWatcherTakesAPrivateTicketAndAcks) {
  TempDir tmp;
  Recorder rec;
  shs::TicketWatcher w(tmp.path(), rec.handler());
  CHECK(w.Start());
  w.Stop();  // scanned by hand below
  const std::string dir = w.directory();
  CHECK(shs_test::WriteFile(dir + "/" + kNonce + ".json", TicketJson(kNonce), 0600));
  w.ScanNow();
  CHECK(rec.count() == 1);
  if (rec.count() == 1) {
    CHECK(rec.seen[0].token == kToken);
    CHECK(rec.seen[0].nonce == kNonce);
  }
  CHECK(!shs_test::Exists(dir + "/" + kNonce + ".json"));
  CHECK(shs_test::ReadFile(dir + "/" + kNonce + ".ack") == shs::AckJson(shs::TicketAck::kOk));
  CHECK(shs_test::FileMode(dir + "/" + kNonce + ".ack") == 0600);
}

TEST(TicketWatcherRefusesTicketsOthersCanRead) {
  TempDir tmp;
  Recorder rec;
  shs::TicketWatcher w(tmp.path(), rec.handler());
  CHECK(w.Start());
  w.Stop();
  const std::string dir = w.directory();
  for (unsigned mode : {0644u, 0640u, 0604u, 0660u}) {
    CHECK(shs_test::WriteFile(dir + "/" + kNonce + ".json", TicketJson(kNonce), mode));
    w.ScanNow();
    // Deleted unread, no answer.
    CHECK(!shs_test::Exists(dir + "/" + kNonce + ".json"));
  }
  CHECK(rec.count() == 0);
  CHECK(!shs_test::Exists(dir + "/" + kNonce + ".ack"));
}

TEST(TicketWatcherRefusesSymlinksAndHardLinks) {
  TempDir tmp;
  Recorder rec;
  shs::TicketWatcher w(tmp.path(), rec.handler());
  CHECK(w.Start());
  w.Stop();
  const std::string dir = w.directory();
  // A symlink to a private ticket elsewhere: not followed, the target stays.
  const std::string elsewhere = tmp.path() + "/elsewhere.json";
  CHECK(shs_test::WriteFile(elsewhere, TicketJson(kNonce), 0600));
  CHECK(symlink(elsewhere.c_str(), (dir + "/" + kNonce + ".json").c_str()) == 0);
  w.ScanNow();
  CHECK(rec.count() == 0);
  CHECK(shs_test::Exists(elsewhere));
  CHECK(!shs_test::Exists(dir + "/" + kNonce + ".json"));
  // A second hard link to the ticket.
  const std::string other = "fedcba9876543210";
  CHECK(shs_test::WriteFile(dir + "/" + other + ".json", TicketJson(other), 0600));
  CHECK(link((dir + "/" + other + ".json").c_str(), (tmp.path() + "/hard").c_str()) == 0);
  w.ScanNow();
  CHECK(rec.count() == 0);
  CHECK(!shs_test::Exists(dir + "/" + other + ".ack"));
}

TEST(TicketWatcherRefusesFoldersThatAreNotPrivate) {
  {
    TempDir tmp;
    CHECK(mkdir((tmp.path() + "/screen-host").c_str(), 0700) == 0);
    CHECK(mkdir((tmp.path() + "/screen-host/tickets").c_str(), 0700) == 0);
    chmod((tmp.path() + "/screen-host/tickets").c_str(), 0755);
    Recorder rec;
    shs::TicketWatcher w(tmp.path(), rec.handler());
    CHECK(!w.Start());
  }
  {
    // screen-host is a symlink to a private folder.
    TempDir tmp;
    const std::string real = tmp.path() + "/real";
    CHECK(mkdir(real.c_str(), 0700) == 0);
    CHECK(symlink(real.c_str(), (tmp.path() + "/screen-host").c_str()) == 0);
    Recorder rec;
    shs::TicketWatcher w(tmp.path(), rec.handler());
    CHECK(!w.Start());
    CHECK(!shs_test::Exists(real + "/tickets"));
  }
  {
    // The folder became readable by others after the start: nothing is taken.
    TempDir tmp;
    Recorder rec;
    shs::TicketWatcher w(tmp.path(), rec.handler());
    CHECK(w.Start());
    w.Stop();
    CHECK(shs_test::WriteFile(w.directory() + "/" + kNonce + ".json", TicketJson(kNonce), 0600));
    chmod(w.directory().c_str(), 0750);
    w.ScanNow();
    CHECK(rec.count() == 0);
  }
}

TEST(TicketWatcherRefusesBadTicketsAndSweepsOldFiles) {
  TempDir tmp;
  Recorder rec;
  shs::TicketWatcher w(tmp.path(), rec.handler());
  CHECK(w.Start());
  w.Stop();
  const std::string dir = w.directory();
  // The nonce inside must be the file's.
  CHECK(shs_test::WriteFile(dir + "/" + kNonce + ".json", TicketJson("1111111111111111"), 0600));
  w.ScanNow();
  CHECK(rec.count() == 0);
  CHECK(!shs_test::Exists(dir + "/" + kNonce + ".json"));
  // Files older than 60 s go; other names stay.
  const std::string oldAck = dir + "/" + kNonce + ".ack";
  const std::string tmpFile = dir + "/.x.tmp";
  const std::string foreign = dir + "/notes.txt";
  for (const std::string& p : {oldAck, tmpFile, foreign}) CHECK(shs_test::WriteFile(p, "x", 0600));
  struct timeval old[2];
  gettimeofday(&old[0], nullptr);
  old[0].tv_sec -= 120;
  old[1] = old[0];
  for (const std::string& p : {oldAck, tmpFile, foreign}) utimes(p.c_str(), old);
  w.ScanNow();
  CHECK(!shs_test::Exists(oldAck));
  CHECK(!shs_test::Exists(tmpFile));
  CHECK(shs_test::Exists(foreign));
}

TEST(TicketWatcherSeesNewTicketsPromptly) {
  TempDir tmp;
  Recorder rec;
  shs::TicketWatcher w(tmp.path(), rec.handler());
  CHECK(w.Start());
  const auto t0 = std::chrono::steady_clock::now();
  // Written as the CLI does: a temp file renamed into place.
  CHECK(shs::posixfs::WritePrivateFileAtomic(w.directory(), kNonce + ".json", TicketJson(kNonce)));
  while (rec.count() == 0 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  CHECK(rec.count() == 1);
  CHECK(ms < 500);
  for (int i = 0; i < 100 && !shs_test::Exists(w.directory() + "/" + kNonce + ".ack"); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(shs_test::Exists(w.directory() + "/" + kNonce + ".ack"));
  w.Stop();
}

}  // namespace
