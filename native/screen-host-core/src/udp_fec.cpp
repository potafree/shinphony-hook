#include "screen_host/udp_fec.h"

#include <cstring>
#include <vector>

namespace shs::udp {

namespace {

struct GfTables {
  uint8_t exp[512];
  uint8_t log[256];
  GfTables() {
    unsigned x = 1;
    for (int i = 0; i < 255; ++i) {
      exp[i] = static_cast<uint8_t>(x);
      log[x] = static_cast<uint8_t>(i);
      x <<= 1;
      if (x & 0x100) x ^= 0x11d;
    }
    for (int i = 255; i < 512; ++i) exp[i] = exp[i - 255];
    log[0] = 0;  // unused
  }
};

const GfTables& Tables() {
  static const GfTables t;
  return t;
}

// dst ^= c * src over n bytes.
void MulAdd(uint8_t* dst, const uint8_t* src, uint8_t c, size_t n) {
  if (c == 0 || n == 0) return;
  if (c == 1) {
    for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(dst[i] ^ src[i]);
    return;
  }
  uint8_t table[256];
  for (int v = 0; v < 256; ++v) table[v] = GfMul(c, static_cast<uint8_t>(v));
  for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(dst[i] ^ table[src[i]]);
}

bool ValidShape(int k, int m) { return k >= 1 && k <= kMaxDataShards && m >= 0 && m <= kMaxParityShards; }

}  // namespace

uint8_t GfMul(uint8_t a, uint8_t b) {
  if (a == 0 || b == 0) return 0;
  const auto& t = Tables();
  return t.exp[t.log[a] + t.log[b]];
}

uint8_t GfDiv(uint8_t a, uint8_t b) {
  if (a == 0 || b == 0) return 0;
  const auto& t = Tables();
  return t.exp[t.log[a] + 255 - t.log[b]];
}

uint8_t GfInv(uint8_t a) { return GfDiv(1, a); }

uint8_t CauchyCoefficient(int parityRow, int dataShard) {
  return GfInv(static_cast<uint8_t>(dataShard ^ (kMaxDataShards + parityRow)));
}

bool FecEncode(int k, int m, const uint8_t* const* data, const size_t* dataLen, size_t len, uint8_t* const* parity) {
  if (!ValidShape(k, m)) return false;
  for (int j = 0; j < m; ++j) {
    std::memset(parity[j], 0, len);
    for (int i = 0; i < k; ++i) {
      const size_t n = dataLen[i] < len ? dataLen[i] : len;
      MulAdd(parity[j], data[i], CauchyCoefficient(j, i), n);
    }
  }
  return true;
}

bool FecDecode(int k, int m, uint8_t* const* shards, const bool* present, size_t len) {
  if (!ValidShape(k, m)) return false;
  int missing[kMaxDataShards];
  int nMissing = 0;
  for (int i = 0; i < k; ++i)
    if (!present[i]) missing[nMissing++] = i;
  if (nMissing == 0) return true;
  int parityRows[kMaxParityShards];
  int nParity = 0;
  for (int j = 0; j < m && nParity < nMissing; ++j)
    if (present[k + j]) parityRows[nParity++] = j;
  if (nParity < nMissing) return false;

  // For each used parity row j: P_j - sum_{present i} C[j][i] D_i
  //   = sum_{missing d} C[j][d] D_d.
  // Solve the nMissing x nMissing system A x = b with A[r][c] = C[row r][missing c].
  uint8_t a[kMaxParityShards][kMaxParityShards];
  for (int r = 0; r < nMissing; ++r)
    for (int c = 0; c < nMissing; ++c) a[r][c] = CauchyCoefficient(parityRows[r], missing[c]);
  // Invert A by Gauss-Jordan (a Cauchy submatrix is always invertible).
  uint8_t inv[kMaxParityShards][kMaxParityShards] = {};
  for (int r = 0; r < nMissing; ++r) inv[r][r] = 1;
  for (int col = 0; col < nMissing; ++col) {
    int pivot = col;
    while (pivot < nMissing && a[pivot][col] == 0) ++pivot;
    if (pivot == nMissing) return false;
    if (pivot != col) {
      for (int c = 0; c < nMissing; ++c) {
        uint8_t t = a[col][c]; a[col][c] = a[pivot][c]; a[pivot][c] = t;
        t = inv[col][c]; inv[col][c] = inv[pivot][c]; inv[pivot][c] = t;
      }
    }
    const uint8_t scale = GfInv(a[col][col]);
    for (int c = 0; c < nMissing; ++c) {
      a[col][c] = GfMul(a[col][c], scale);
      inv[col][c] = GfMul(inv[col][c], scale);
    }
    for (int r = 0; r < nMissing; ++r) {
      if (r == col || a[r][col] == 0) continue;
      const uint8_t f = a[r][col];
      for (int c = 0; c < nMissing; ++c) {
        a[r][c] = static_cast<uint8_t>(a[r][c] ^ GfMul(f, a[col][c]));
        inv[r][c] = static_cast<uint8_t>(inv[r][c] ^ GfMul(f, inv[col][c]));
      }
    }
  }
  // b_r = P_{row r} minus the present data shards' share. Each missing shard
  // d = sum_r inv[d][r] * b_r.
  std::vector<uint8_t> b(static_cast<size_t>(nMissing) * len);
  for (int r = 0; r < nMissing; ++r) {
    uint8_t* br = b.data() + static_cast<size_t>(r) * len;
    std::memcpy(br, shards[k + parityRows[r]], len);
    for (int i = 0; i < k; ++i)
      if (present[i]) MulAdd(br, shards[i], CauchyCoefficient(parityRows[r], i), len);
  }
  for (int d = 0; d < nMissing; ++d) {
    uint8_t* out = shards[missing[d]];
    std::memset(out, 0, len);
    for (int r = 0; r < nMissing; ++r) MulAdd(out, b.data() + static_cast<size_t>(r) * len, inv[d][r], len);
  }
  return true;
}

}  // namespace shs::udp
