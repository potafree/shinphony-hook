#include "screen_host/input_linux.h"

namespace shs {

std::unique_ptr<InputBackend> MakeEisBackend(int, const EisTarget&, int, std::string* error) {
  if (error) *error = "not yet";
  return nullptr;
}

}  // namespace shs
