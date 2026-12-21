// Owner-only files and folders for the host's state (POSIX): a private
// folder is a real directory (no symlink) owned by this user with no group
// or other permission bits; a private file is a regular file with one link,
// owned by this user, mode 0600 or stricter. Files are written atomically
// (a 0600 temp file created exclusively without following links, then
// renamed over the target).
#pragma once

#include <sys/stat.h>

#include <cstddef>
#include <optional>
#include <string>

namespace shs::posixfs {

bool PrivateDirStat(const struct stat& st);
bool PrivateFileStat(const struct stat& st);

// The path names a private folder (checked with lstat and again on the
// opened folder).
bool IsPrivateDir(const std::string& path);
// Creates the folder with mode 0700 when missing; true when it is private.
bool MakePrivateDir(const std::string& path);
// Opens a private folder (O_DIRECTORY | O_NOFOLLOW); -1 when it is not one.
int OpenPrivateDir(const std::string& path);

// The content of a private file of at most maxBytes, read without
// following links; nullopt when it is missing, not private or too large.
std::optional<std::string> ReadPrivateFile(const std::string& path, size_t maxBytes);

// Writes dir/name atomically as a private file; dir must be private.
bool WritePrivateFileAtomic(const std::string& dir, const std::string& name, const std::string& content);

}  // namespace shs::posixfs
