// Systematic Cauchy Reed-Solomon erasure code over GF(2^8) (primitive
// polynomial x^8 + x^4 + x^3 + x^2 + 1, 0x11d). A block has k <= 32 data
// shards and m <= 12 parity shards; parity row j is
//   P_j = sum_i C[j][i] * D_i,  C[j][i] = 1 / (X_i + Y_j),  X_i = i, Y_j = 32 + j
// (addition is XOR). Any k of the k + m shards rebuild the data shards. Data
// shards shorter than the block's shard length count as zero-padded.
#pragma once

#include <cstddef>
#include <cstdint>

namespace shs::udp {

constexpr int kMaxDataShards = 32;
constexpr int kMaxParityShards = 12;

uint8_t GfMul(uint8_t a, uint8_t b);
// b must not be 0.
uint8_t GfDiv(uint8_t a, uint8_t b);
uint8_t GfInv(uint8_t a);
uint8_t CauchyCoefficient(int parityRow, int dataShard);

// data[i] holds dataLen[i] <= len bytes (the rest is zero); writes m parity
// shards of len bytes. False on k or m out of range.
bool FecEncode(int k, int m, const uint8_t* const* data, const size_t* dataLen, size_t len, uint8_t* const* parity);

// shards[0..k+m) are len-byte buffers: data shards first, then parity.
// present[i] says which hold what was sent (data shards zero-padded to len).
// Rebuilds the missing data shards in place; false when fewer than k shards
// are present. Parity buffers are not rebuilt.
bool FecDecode(int k, int m, uint8_t* const* shards, const bool* present, size_t len);

}  // namespace shs::udp
