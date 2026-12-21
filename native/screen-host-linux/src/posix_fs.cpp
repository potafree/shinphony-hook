#include "screen_host/posix_fs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include <atomic>

namespace shs::posixfs {

bool PrivateDirStat(const struct stat& st) {
  return S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 077) == 0;
}

bool PrivateFileStat(const struct stat& st) {
  return S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_uid == geteuid() && (st.st_mode & 077) == 0;
}

int OpenPrivateDir(const std::string& path) {
  struct stat before{};
  if (lstat(path.c_str(), &before) != 0 || !PrivateDirStat(before)) return -1;
  const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  struct stat st{};
  // The same folder as the one checked by name, and still private.
  if (fstat(fd, &st) != 0 || !PrivateDirStat(st) || st.st_dev != before.st_dev || st.st_ino != before.st_ino) {
    close(fd);
    return -1;
  }
  return fd;
}

bool IsPrivateDir(const std::string& path) {
  const int fd = OpenPrivateDir(path);
  if (fd < 0) return false;
  close(fd);
  return true;
}

bool MakePrivateDir(const std::string& path) {
  if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return false;
  return IsPrivateDir(path);
}

std::optional<std::string> ReadPrivateFile(const std::string& path, size_t maxBytes) {
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  struct stat st{};
  std::optional<std::string> out;
  if (fstat(fd, &st) == 0 && PrivateFileStat(st) && st.st_size >= 0 && static_cast<size_t>(st.st_size) <= maxBytes) {
    std::string body(static_cast<size_t>(st.st_size), '\0');
    size_t off = 0;
    while (off < body.size()) {
      const ssize_t n = read(fd, body.data() + off, body.size() - off);
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
    if (off == body.size()) out = std::move(body);
  }
  close(fd);
  return out;
}

bool WritePrivateFileAtomic(const std::string& dir, const std::string& name, const std::string& content) {
  static std::atomic<unsigned> counter{0};
  const int dfd = OpenPrivateDir(dir);
  if (dfd < 0) return false;
  const std::string tmp = "." + name + "." + std::to_string(getpid()) + "." + std::to_string(counter++) + ".tmp";
  bool ok = false;
  const int fd = openat(dfd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd >= 0) {
    // The mode is exact whatever the umask.
    ok = fchmod(fd, 0600) == 0;
    size_t off = 0;
    while (ok && off < content.size()) {
      const ssize_t n = write(fd, content.data() + off, content.size() - off);
      if (n <= 0) ok = false;
      else off += static_cast<size_t>(n);
    }
    ok = ok && fsync(fd) == 0;
    ok = close(fd) == 0 && ok;
    if (ok) ok = renameat(dfd, tmp.c_str(), dfd, name.c_str()) == 0;
    if (!ok) unlinkat(dfd, tmp.c_str(), 0);
  }
  close(dfd);
  return ok;
}

}  // namespace shs::posixfs
