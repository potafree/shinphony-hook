#include "screen_host/udp_crypto.h"

#include <cstring>

namespace shs::udp {

namespace {

uint32_t Le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

void PutLe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

void PutLe64(uint8_t* p, uint64_t v) {
  PutLe32(p, static_cast<uint32_t>(v));
  PutLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

uint32_t Be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void PutBe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

void PutBe64(uint8_t* p, uint64_t v) {
  PutBe32(p, static_cast<uint32_t>(v >> 32));
  PutBe32(p + 4, static_cast<uint32_t>(v));
}

uint32_t Rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }
uint32_t Rotr(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }

void QuarterRound(uint32_t* s, int a, int b, int c, int d) {
  s[a] += s[b]; s[d] ^= s[a]; s[d] = Rotl(s[d], 16);
  s[c] += s[d]; s[b] ^= s[c]; s[b] = Rotl(s[b], 12);
  s[a] += s[b]; s[d] ^= s[a]; s[d] = Rotl(s[d], 8);
  s[c] += s[d]; s[b] ^= s[c]; s[b] = Rotl(s[b], 7);
}

// Poly1305 over 26-bit limbs, so 64-bit products never overflow and no
// 128-bit integer type is needed.
class Poly1305State {
 public:
  explicit Poly1305State(const uint8_t key[32]) {
    uint8_t r[16];
    std::memcpy(r, key, 16);
    // RFC 8439 2.5.1 clamp.
    r[3] &= 15; r[7] &= 15; r[11] &= 15; r[15] &= 15;
    r[4] &= 252; r[8] &= 252; r[12] &= 252;
    r_[0] = Le32(r) & kMask;
    r_[1] = (Le32(r + 3) >> 2) & kMask;
    r_[2] = (Le32(r + 6) >> 4) & kMask;
    r_[3] = (Le32(r + 9) >> 6) & kMask;
    r_[4] = Le32(r + 12) >> 8;
    for (int i = 0; i < 4; ++i) s_[i] = Le32(key + 16 + 4 * i);
    SecureZero(r, sizeof(r));
  }
  ~Poly1305State() {
    SecureZero(r_, sizeof(r_));
    SecureZero(s_, sizeof(s_));
    SecureZero(h_, sizeof(h_));
    SecureZero(buf_, sizeof(buf_));
  }

  void Update(const uint8_t* m, size_t len) {
    if (bufLen_) {
      while (len && bufLen_ < 16) {
        buf_[bufLen_++] = *m++;
        --len;
      }
      if (bufLen_ < 16) return;
      Block(buf_, kHiBit);
      bufLen_ = 0;
    }
    while (len >= 16) {
      Block(m, kHiBit);
      m += 16;
      len -= 16;
    }
    while (len) {
      buf_[bufLen_++] = *m++;
      --len;
    }
  }

  // Pads to a 16-byte boundary with zeros, as the AEAD does.
  void PadToBlock() {
    if (!bufLen_) return;
    std::memset(buf_ + bufLen_, 0, 16 - bufLen_);
    Block(buf_, kHiBit);
    bufLen_ = 0;
  }

  void Final(uint8_t tag[16]) {
    if (bufLen_) {
      buf_[bufLen_] = 1;
      std::memset(buf_ + bufLen_ + 1, 0, 15 - bufLen_);
      Block(buf_, 0);
      bufLen_ = 0;
    }
    uint32_t h0 = h_[0], h1 = h_[1], h2 = h_[2], h3 = h_[3], h4 = h_[4];
    uint32_t c = h1 >> 26; h1 &= kMask;
    h2 += c; c = h2 >> 26; h2 &= kMask;
    h3 += c; c = h3 >> 26; h3 &= kMask;
    h4 += c; c = h4 >> 26; h4 &= kMask;
    h0 += c * 5; c = h0 >> 26; h0 &= kMask;
    h1 += c;
    // g = h + 5 - 2^130; keep g when it did not go negative.
    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= kMask;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= kMask;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= kMask;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= kMask;
    uint32_t g4 = h4 + c - (1u << 26);
    const uint32_t keepG = (g4 >> 31) - 1;  // all ones when g4 >= 0
    g4 &= kMask;
    h0 = (h0 & ~keepG) | (g0 & keepG);
    h1 = (h1 & ~keepG) | (g1 & keepG);
    h2 = (h2 & ~keepG) | (g2 & keepG);
    h3 = (h3 & ~keepG) | (g3 & keepG);
    h4 = (h4 & ~keepG) | (g4 & keepG);
    // h mod 2^128 as four 32-bit words, plus s.
    const uint32_t w0 = h0 | (h1 << 26);
    const uint32_t w1 = (h1 >> 6) | (h2 << 20);
    const uint32_t w2 = (h2 >> 12) | (h3 << 14);
    const uint32_t w3 = (h3 >> 18) | (h4 << 8);
    uint64_t f = static_cast<uint64_t>(w0) + s_[0];
    PutLe32(tag, static_cast<uint32_t>(f));
    f = static_cast<uint64_t>(w1) + s_[1] + (f >> 32);
    PutLe32(tag + 4, static_cast<uint32_t>(f));
    f = static_cast<uint64_t>(w2) + s_[2] + (f >> 32);
    PutLe32(tag + 8, static_cast<uint32_t>(f));
    f = static_cast<uint64_t>(w3) + s_[3] + (f >> 32);
    PutLe32(tag + 12, static_cast<uint32_t>(f));
  }

 private:
  static constexpr uint32_t kMask = 0x3ffffff;
  static constexpr uint32_t kHiBit = 1u << 24;

  void Block(const uint8_t* m, uint32_t hibit) {
    const uint64_t r0 = r_[0], r1 = r_[1], r2 = r_[2], r3 = r_[3], r4 = r_[4];
    const uint64_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    const uint64_t h0 = h_[0] + (Le32(m) & kMask);
    const uint64_t h1 = h_[1] + ((Le32(m + 3) >> 2) & kMask);
    const uint64_t h2 = h_[2] + ((Le32(m + 6) >> 4) & kMask);
    const uint64_t h3 = h_[3] + ((Le32(m + 9) >> 6) & kMask);
    const uint64_t h4 = h_[4] + ((Le32(m + 12) >> 8) | hibit);
    uint64_t d0 = h0 * r0 + h1 * s4 + h2 * s3 + h3 * s2 + h4 * s1;
    uint64_t d1 = h0 * r1 + h1 * r0 + h2 * s4 + h3 * s3 + h4 * s2;
    uint64_t d2 = h0 * r2 + h1 * r1 + h2 * r0 + h3 * s4 + h4 * s3;
    uint64_t d3 = h0 * r3 + h1 * r2 + h2 * r1 + h3 * r0 + h4 * s4;
    uint64_t d4 = h0 * r4 + h1 * r3 + h2 * r2 + h3 * r1 + h4 * r0;
    uint64_t c = d0 >> 26; h_[0] = static_cast<uint32_t>(d0) & kMask;
    d1 += c; c = d1 >> 26; h_[1] = static_cast<uint32_t>(d1) & kMask;
    d2 += c; c = d2 >> 26; h_[2] = static_cast<uint32_t>(d2) & kMask;
    d3 += c; c = d3 >> 26; h_[3] = static_cast<uint32_t>(d3) & kMask;
    d4 += c; c = d4 >> 26; h_[4] = static_cast<uint32_t>(d4) & kMask;
    const uint64_t low = h_[0] + c * 5;
    h_[0] = static_cast<uint32_t>(low) & kMask;
    h_[1] += static_cast<uint32_t>(low >> 26);
  }

  uint32_t r_[5];
  uint32_t s_[4];
  uint32_t h_[5] = {0, 0, 0, 0, 0};
  uint8_t buf_[16];
  size_t bufLen_ = 0;
};

const uint32_t kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

}  // namespace

void SecureZero(void* p, size_t n) {
  volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
  while (n--) *v++ = 0;
}

bool ConstantTimeEqual(const uint8_t* a, const uint8_t* b, size_t n) {
  uint8_t diff = 0;
  for (size_t i = 0; i < n; ++i) diff = static_cast<uint8_t>(diff | (a[i] ^ b[i]));
  // volatile keeps the comparison from being turned into an early exit.
  volatile uint8_t result = diff;
  return result == 0;
}

void ChaCha20Block(const uint8_t key[kKeySize], uint32_t counter, const uint8_t nonce[kNonceSize], uint8_t out[64]) {
  uint32_t init[16];
  init[0] = 0x61707865;
  init[1] = 0x3320646e;
  init[2] = 0x79622d32;
  init[3] = 0x6b206574;
  for (int i = 0; i < 8; ++i) init[4 + i] = Le32(key + 4 * i);
  init[12] = counter;
  for (int i = 0; i < 3; ++i) init[13 + i] = Le32(nonce + 4 * i);
  uint32_t s[16];
  std::memcpy(s, init, sizeof(s));
  for (int i = 0; i < 10; ++i) {
    QuarterRound(s, 0, 4, 8, 12);
    QuarterRound(s, 1, 5, 9, 13);
    QuarterRound(s, 2, 6, 10, 14);
    QuarterRound(s, 3, 7, 11, 15);
    QuarterRound(s, 0, 5, 10, 15);
    QuarterRound(s, 1, 6, 11, 12);
    QuarterRound(s, 2, 7, 8, 13);
    QuarterRound(s, 3, 4, 9, 14);
  }
  for (int i = 0; i < 16; ++i) PutLe32(out + 4 * i, s[i] + init[i]);
  SecureZero(init, sizeof(init));
  SecureZero(s, sizeof(s));
}

void ChaCha20Xor(const uint8_t key[kKeySize], uint32_t counter, const uint8_t nonce[kNonceSize], const uint8_t* in,
                 uint8_t* out, size_t len) {
  uint8_t block[64];
  while (len) {
    ChaCha20Block(key, counter++, nonce, block);
    const size_t n = len < 64 ? len : 64;
    for (size_t i = 0; i < n; ++i) out[i] = static_cast<uint8_t>(in[i] ^ block[i]);
    in += n;
    out += n;
    len -= n;
  }
  SecureZero(block, sizeof(block));
}

void Poly1305(const uint8_t key[32], const uint8_t* msg, size_t len, uint8_t tag[kTagSize]) {
  Poly1305State st(key);
  st.Update(msg, len);
  st.Final(tag);
}

namespace {

void AeadTag(const uint8_t key[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* aad, size_t aadLen,
             const uint8_t* ct, size_t len, uint8_t tag[kTagSize]) {
  uint8_t block0[64];
  ChaCha20Block(key, 0, nonce, block0);
  Poly1305State st(block0);
  SecureZero(block0, sizeof(block0));
  st.Update(aad, aadLen);
  st.PadToBlock();
  st.Update(ct, len);
  st.PadToBlock();
  uint8_t lens[16];
  PutLe64(lens, aadLen);
  PutLe64(lens + 8, len);
  st.Update(lens, 16);
  st.Final(tag);
}

}  // namespace

void AeadSeal(const uint8_t key[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* aad, size_t aadLen,
              const uint8_t* pt, size_t len, uint8_t* out) {
  ChaCha20Xor(key, 1, nonce, pt, out, len);
  AeadTag(key, nonce, aad, aadLen, out, len, out + len);
}

bool AeadOpen(const uint8_t key[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* aad, size_t aadLen,
              const uint8_t* ct, size_t ctLen, uint8_t* out) {
  if (ctLen < kTagSize) return false;
  const size_t len = ctLen - kTagSize;
  uint8_t tag[kTagSize];
  AeadTag(key, nonce, aad, aadLen, ct, len, tag);
  const bool ok = ConstantTimeEqual(tag, ct + len, kTagSize);
  SecureZero(tag, sizeof(tag));
  if (!ok) return false;
  ChaCha20Xor(key, 1, nonce, ct, out, len);
  return true;
}

Sha256::Sha256() {
  static const uint32_t kInit[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::memcpy(h_, kInit, sizeof(h_));
}

void Sha256::Block(const uint8_t* p) {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) w[i] = Be32(p + 4 * i);
  for (int i = 16; i < 64; ++i) {
    const uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
  for (int i = 0; i < 64; ++i) {
    const uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
    const uint32_t ch = (e & f) ^ (~e & g);
    const uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
    const uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
    const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t t2 = S0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
  h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
  SecureZero(w, sizeof(w));
}

void Sha256::Update(const uint8_t* data, size_t len) {
  total_ += len;
  while (len) {
    if (bufLen_ == 0 && len >= 64) {
      Block(data);
      data += 64;
      len -= 64;
      continue;
    }
    const size_t n = (64 - bufLen_) < len ? (64 - bufLen_) : len;
    std::memcpy(buf_ + bufLen_, data, n);
    bufLen_ += n;
    data += n;
    len -= n;
    if (bufLen_ == 64) {
      Block(buf_);
      bufLen_ = 0;
    }
  }
}

void Sha256::Final(uint8_t out[kSha256Size]) {
  const uint64_t bits = total_ * 8;
  const uint8_t one = 0x80;
  const uint8_t zero = 0;
  Update(&one, 1);
  while (bufLen_ != 56) Update(&zero, 1);
  uint8_t len[8];
  PutBe64(len, bits);
  Update(len, 8);
  for (int i = 0; i < 8; ++i) PutBe32(out + 4 * i, h_[i]);
  SecureZero(h_, sizeof(h_));
  SecureZero(buf_, sizeof(buf_));
}

std::array<uint8_t, kSha256Size> Sha256::Hash(const uint8_t* data, size_t len) {
  std::array<uint8_t, kSha256Size> out{};
  Sha256 s;
  s.Update(data, len);
  s.Final(out.data());
  return out;
}

void HmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* msg, size_t len, uint8_t out[kSha256Size]) {
  uint8_t k[64] = {};
  if (keyLen > 64) {
    Sha256 s;
    s.Update(key, keyLen);
    s.Final(k);
  } else if (keyLen) {
    std::memcpy(k, key, keyLen);
  }
  uint8_t pad[64];
  for (int i = 0; i < 64; ++i) pad[i] = static_cast<uint8_t>(k[i] ^ 0x36);
  uint8_t inner[kSha256Size];
  Sha256 in;
  in.Update(pad, 64);
  in.Update(msg, len);
  in.Final(inner);
  for (int i = 0; i < 64; ++i) pad[i] = static_cast<uint8_t>(k[i] ^ 0x5c);
  Sha256 outer;
  outer.Update(pad, 64);
  outer.Update(inner, sizeof(inner));
  outer.Final(out);
  SecureZero(k, sizeof(k));
  SecureZero(pad, sizeof(pad));
  SecureZero(inner, sizeof(inner));
}

void HkdfExtract(const uint8_t* salt, size_t saltLen, const uint8_t* ikm, size_t ikmLen, uint8_t prk[kSha256Size]) {
  const uint8_t zeros[kSha256Size] = {};
  if (!saltLen) {
    salt = zeros;
    saltLen = sizeof(zeros);
  }
  HmacSha256(salt, saltLen, ikm, ikmLen, prk);
}

void HkdfExpand(const uint8_t prk[kSha256Size], const uint8_t* info, size_t infoLen, uint8_t* out, size_t outLen) {
  uint8_t t[kSha256Size];
  size_t tLen = 0;
  uint8_t counter = 1;
  // T(i) = HMAC(PRK, T(i-1) || info || i); info is short here (labels), so a
  // fixed buffer suffices.
  uint8_t msg[kSha256Size + 64 + 1];
  while (outLen && counter != 0 && infoLen <= 64) {
    size_t n = 0;
    std::memcpy(msg, t, tLen);
    n += tLen;
    if (infoLen) std::memcpy(msg + n, info, infoLen);
    n += infoLen;
    msg[n++] = counter++;
    HmacSha256(prk, kSha256Size, msg, n, t);
    tLen = kSha256Size;
    const size_t take = outLen < kSha256Size ? outLen : kSha256Size;
    std::memcpy(out, t, take);
    out += take;
    outLen -= take;
  }
  SecureZero(t, sizeof(t));
  SecureZero(msg, sizeof(msg));
}

namespace {

void ExpandLabel(const uint8_t prk[kSha256Size], const char* label, uint8_t* out, size_t len) {
  HkdfExpand(prk, reinterpret_cast<const uint8_t*>(label), std::strlen(label), out, len);
}

}  // namespace

SessionKeys DeriveSessionKeys(const uint8_t masterSecret[kKeySize], uint64_t sessionId) {
  uint8_t salt[8];
  PutBe64(salt, sessionId);
  uint8_t prk[kSha256Size];
  HkdfExtract(salt, sizeof(salt), masterSecret, kKeySize, prk);
  SessionKeys keys;
  ExpandLabel(prk, "shinphony-udp-v1-c2h", keys.c2h, sizeof(keys.c2h));
  ExpandLabel(prk, "shinphony-udp-v1-h2c", keys.h2c, sizeof(keys.h2c));
  ExpandLabel(prk, "shinphony-udp-v1-iv-c2h", keys.saltC2h, sizeof(keys.saltC2h));
  ExpandLabel(prk, "shinphony-udp-v1-iv-h2c", keys.saltH2c, sizeof(keys.saltH2c));
  ExpandLabel(prk, "shinphony-udp-v1-cookie", keys.token, sizeof(keys.token));
  SecureZero(prk, sizeof(prk));
  return keys;
}

std::array<uint8_t, kNonceSize> MakeNonce(const uint8_t salt[kSaltSize], uint64_t packetSeq) {
  std::array<uint8_t, kNonceSize> n{};
  std::memcpy(n.data(), salt, kSaltSize);
  PutBe64(n.data() + kSaltSize, packetSeq);
  return n;
}

uint32_t PathToken(const uint8_t tokenKey[kKeySize], const uint8_t* ip, size_t ipLen, uint16_t port,
                   uint64_t probeNonce) {
  uint8_t msg[16 + 2 + 8];
  if (ipLen > 16) ipLen = 16;
  std::memcpy(msg, ip, ipLen);
  msg[ipLen] = static_cast<uint8_t>(port >> 8);
  msg[ipLen + 1] = static_cast<uint8_t>(port);
  PutBe64(msg + ipLen + 2, probeNonce);
  uint8_t mac[kSha256Size];
  HmacSha256(tokenKey, kKeySize, msg, ipLen + 10, mac);
  const uint32_t token = Be32(mac);
  SecureZero(mac, sizeof(mac));
  return token;
}

bool ReplayWindow::Check(uint64_t seq) const {
  if (seq == 0) return false;
  if (seq > max_) return true;
  const uint64_t age = max_ - seq;
  if (age >= kSize) return false;
  return ((bits_[age >> 6] >> (age & 63)) & 1) == 0;
}

void ReplayWindow::Accept(uint64_t seq) {
  if (!Check(seq)) return;
  if (seq > max_) {
    const uint64_t shift = seq - max_;
    if (shift >= kSize) {
      bits_[0] = bits_[1] = 0;
    } else if (shift >= 64) {
      bits_[1] = bits_[0] << (shift - 64);
      bits_[0] = 0;
    } else {
      bits_[1] = (bits_[1] << shift) | (bits_[0] >> (64 - shift));
      bits_[0] <<= shift;
    }
    bits_[0] |= 1;
    max_ = seq;
    return;
  }
  const uint64_t age = max_ - seq;
  bits_[age >> 6] |= uint64_t{1} << (age & 63);
}

}  // namespace shs::udp
