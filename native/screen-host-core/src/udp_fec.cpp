// Not implemented yet.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif
#include "screen_host/udp_fec.h"

namespace shs::udp {

uint8_t GfMul(uint8_t, uint8_t) { return 0; }
uint8_t GfDiv(uint8_t, uint8_t) { return 0; }
uint8_t GfInv(uint8_t) { return 0; }
uint8_t CauchyCoefficient(int, int) { return 0; }
bool FecEncode(int, int, const uint8_t* const*, const size_t*, size_t, uint8_t* const*) { return false; }
bool FecDecode(int, int, uint8_t* const*, const bool*, size_t) { return false; }

}  // namespace shs::udp
