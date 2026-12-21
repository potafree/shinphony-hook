#include "screen_host/ticket_watcher_posix.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/inotify.h>
#endif

#include <vector>

#include "screen_host/posix_fs.h"

namespace shs {

namespace {

constexpr size_t kMaxTicketBytes = 4096;

int64_t WallMicros(const struct timespec& ts) {
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000 + ts.tv_nsec / 1000;
}

int64_t WallNowMicros() {
  struct timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  return WallMicros(ts);
}

int64_t ModifiedMicros(const struct stat& st) {
#ifdef __APPLE__
  return WallMicros(st.st_mtimespec);
#else
  return WallMicros(st.st_mtim);
#endif
}

}  // namespace

TicketWatcher::TicketWatcher(std::string stateDir, Handler handler)
    : hostDir_(stateDir + "/screen-host"), dir_(hostDir_ + "/tickets"), handler_(std::move(handler)) {}

TicketWatcher::~TicketWatcher() { Stop(); }

bool TicketWatcher::Start() {
  if (thread_.joinable()) return true;
  if (!posixfs::MakePrivateDir(hostDir_) || !posixfs::MakePrivateDir(dir_)) return false;
  if (pipe(wakeFds_) != 0) return false;
  for (int fd : wakeFds_) fcntl(fd, F_SETFD, FD_CLOEXEC);
  thread_ = std::thread([this] { Run(); });
  return true;
}

void TicketWatcher::Stop() {
  if (thread_.joinable()) {
    const char c = 1;
    (void)!write(wakeFds_[1], &c, 1);
    thread_.join();
  }
  for (int& fd : wakeFds_) {
    if (fd >= 0) close(fd);
    fd = -1;
  }
}

void TicketWatcher::ScanNow() { Scan(); }

void TicketWatcher::Run() {
  int notify = -1;
#ifdef __linux__
  notify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (notify >= 0 && inotify_add_watch(notify, dir_.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE) < 0) {
    close(notify);
    notify = -1;
  }
#endif
  Scan();
  for (;;) {
    pollfd fds[2] = {{wakeFds_[0], POLLIN, 0}, {notify, POLLIN, 0}};
    // With change notification, sweep every second anyway; without, poll
    // every 100 ms.
    const int r = poll(fds, notify >= 0 ? 2 : 1, notify >= 0 ? 1000 : 100);
    if (r > 0 && (fds[0].revents & POLLIN)) break;
    if (r > 0 && notify >= 0 && (fds[1].revents & POLLIN)) {
      char buf[4096];
      while (read(notify, buf, sizeof buf) > 0) {
      }
    }
    Scan();
  }
  if (notify >= 0) close(notify);
}

void TicketWatcher::Scan() {
  std::lock_guard<std::mutex> lock(scanMu_);
  const int dfd = posixfs::OpenPrivateDir(dir_);
  if (dfd < 0) return;
  // fdopendir takes its own descriptor so dfd stays usable for openat.
  const int listFd = dup(dfd);
  DIR* d = listFd >= 0 ? fdopendir(listFd) : nullptr;
  if (!d) {
    if (listFd >= 0) close(listFd);
    close(dfd);
    return;
  }
  std::vector<std::string> names;
  while (dirent* e = readdir(d)) {
    const std::string name = e->d_name;
    if (name != "." && name != ".." && IsHandoffName(name)) names.push_back(name);
  }
  closedir(d);
  const int64_t now = WallNowMicros();
  for (const std::string& name : names) {
    struct stat st{};
    if (fstatat(dfd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
    if (now - ModifiedMicros(st) > kTicketLifetimeMicros) {
      unlinkat(dfd, name.c_str(), 0);
      continue;
    }
    if (auto nonce = TicketNonce(name)) Take(dfd, name, *nonce);
  }
  close(dfd);
}

void TicketWatcher::Take(int dirFd, const std::string& name, const std::string& nonce) {
  std::optional<Ticket> ticket;
  const int fd = openat(dirFd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd >= 0) {
    struct stat st{};
    if (fstat(fd, &st) == 0 && posixfs::PrivateFileStat(st) && st.st_size > 0 &&
        static_cast<size_t>(st.st_size) <= kMaxTicketBytes) {
      std::string body(static_cast<size_t>(st.st_size), '\0');
      size_t off = 0;
      while (off < body.size()) {
        const ssize_t n = read(fd, body.data() + off, body.size() - off);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
      }
      if (off == body.size()) ticket = ParseTicket(body, nonce);
    }
    close(fd);
  }
  // Used once, whatever it held.
  unlinkat(dirFd, name.c_str(), 0);
  if (!ticket) return;
  if (std::optional<TicketAck> answer = handler_(*ticket)) WriteAck(nonce, *answer);
}

void TicketWatcher::WriteAck(const std::string& nonce, TicketAck ack) {
  posixfs::WritePrivateFileAtomic(dir_, nonce + ".ack", AckJson(ack));
}

}  // namespace shs
