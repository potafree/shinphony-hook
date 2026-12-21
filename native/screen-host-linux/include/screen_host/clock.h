// Monotonic microseconds (CLOCK_MONOTONIC), the clock VideoFrame stamps use.
#pragma once

#include <cstdint>

namespace shs {

int64_t NowMicros();

}  // namespace shs
