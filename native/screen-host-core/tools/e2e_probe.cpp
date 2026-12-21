#include "e2e_probe.h"

#include <chrono>
#include <ostream>

namespace shs::probe {

int64_t NowMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool HostReader::Feed(const uint8_t*, size_t, std::vector<HostMessage>*) { return false; }

Result Run(const Options&) { return Result{}; }

std::string ToJson(const Result&) { return "{}"; }

int Main(int, const char* const*, std::istream&, std::ostream& out, std::ostream&) {
  out << "{}\n";
  return 1;
}

}  // namespace shs::probe
