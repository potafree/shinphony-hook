// Not written yet: nothing is private.
#include "screen_host/posix_fs.h"

namespace shs::posixfs {

bool PrivateDirStat(const struct stat&) { return false; }
bool PrivateFileStat(const struct stat&) { return false; }
bool IsPrivateDir(const std::string&) { return false; }
bool MakePrivateDir(const std::string&) { return false; }
int OpenPrivateDir(const std::string&) { return -1; }
std::optional<std::string> ReadPrivateFile(const std::string&, size_t) { return std::nullopt; }
bool WritePrivateFileAtomic(const std::string&, const std::string&, const std::string&) { return false; }

}  // namespace shs::posixfs
