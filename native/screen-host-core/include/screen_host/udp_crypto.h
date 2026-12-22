// Engine C UDP media v1 cryptography, self-contained and portable:
//  - ChaCha20 and Poly1305 and their AEAD construction (RFC 8439),
//  - SHA-256 (FIPS 180-4), HMAC-SHA256 (RFC 2104) and HKDF-SHA256 (RFC 5869),
//  - the per-session directional keys, the 96-bit nonce and the path token,
//  - a 128-packet anti-replay window (RFC 6479 style).
// No allocation, no exceptions, no platform calls. Not thread-safe.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace shs::udp {

constexpr size_t kKeySize = 32;
constexpr size_t kNonceSize = 12;
constexpr size_t kTagSize = 16;
constexpr size_t kSaltSize = 4;
constexpr size_t kSha256Size = 32;

// Overwrites n bytes in a way the compiler may not remove.
void SecureZero(void* p, size_t n);
// True when a and b hold the same n bytes; the time taken does not depend on
// where they differ.
bool ConstantTimeEqual(const uint8_t* a, const uint8_t* b, size_t n);

// RFC 8439 2.3: one 64-byte keystream block.
void ChaCha20Block(const uint8_t key[kKeySize], uint32_t counter, const uint8_t nonce[kNonceSize], uint8_t out[64]);
// RFC 8439 2.4: out = in XOR keystream starting at block `counter`. in and out
// may be the same buffer.
void ChaCha20Xor(const uint8_t key[kKeySize], uint32_t counter, const uint8_t nonce[kNonceSize], const uint8_t* in,
                 uint8_t* out, size_t len);
// RFC 8439 2.5: the one-time authenticator.
void Poly1305(const uint8_t key[32], const uint8_t* msg, size_t len, uint8_t tag[kTagSize]);

// RFC 8439 2.8. Seal writes len ciphertext bytes followed by the 16-byte tag
// to out (out may equal pt). Open checks the tag in constant time before it
// writes anything: on a bad tag it returns false and out is untouched.
// ctLen counts the tag.
void AeadSeal(const uint8_t key[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* aad, size_t aadLen,
              const uint8_t* pt, size_t len, uint8_t* out);
bool AeadOpen(const uint8_t key[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* aad, size_t aadLen,
              const uint8_t* ct, size_t ctLen, uint8_t* out);

class Sha256 {
 public:
  Sha256();
  void Update(const uint8_t* data, size_t len);
  void Final(uint8_t out[kSha256Size]);
  static std::array<uint8_t, kSha256Size> Hash(const uint8_t* data, size_t len);

 private:
  void Block(const uint8_t* p);
  uint32_t h_[8];
  uint8_t buf_[64];
  size_t bufLen_ = 0;
  uint64_t total_ = 0;
};

void HmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* msg, size_t len, uint8_t out[kSha256Size]);
// RFC 5869. Expand writes outLen <= 255 * 32 bytes.
void HkdfExtract(const uint8_t* salt, size_t saltLen, const uint8_t* ikm, size_t ikmLen, uint8_t prk[kSha256Size]);
void HkdfExpand(const uint8_t prk[kSha256Size], const uint8_t* info, size_t infoLen, uint8_t* out, size_t outLen);

// HKDF-SHA256(ikm = udp_master_secret, salt = session_id as 8 big-endian
// bytes), expanded once per label:
//   c2h   "shinphony-udp-v1-c2h"     32  client -> host AEAD key
//   h2c   "shinphony-udp-v1-h2c"     32  host -> client AEAD key
//   saltC2h "shinphony-udp-v1-iv-c2h" 4  nonce prefix, client -> host
//   saltH2c "shinphony-udp-v1-iv-h2c" 4  nonce prefix, host -> client
//   token "shinphony-udp-v1-cookie"  32  host only: path tokens
// The destructor zeroes every key.
struct SessionKeys {
  uint8_t c2h[kKeySize];
  uint8_t h2c[kKeySize];
  uint8_t saltC2h[kSaltSize];
  uint8_t saltH2c[kSaltSize];
  uint8_t token[kKeySize];

  SessionKeys() = default;
  SessionKeys(const SessionKeys&) = default;
  SessionKeys& operator=(const SessionKeys&) = default;
  ~SessionKeys() { Wipe(); }
  void Wipe() { SecureZero(this, sizeof(*this)); }
};
SessionKeys DeriveSessionKeys(const uint8_t masterSecret[kKeySize], uint64_t sessionId);

// Nonce96 = salt (4 bytes) || packetSeq (8 bytes, big-endian).
std::array<uint8_t, kNonceSize> MakeNonce(const uint8_t salt[kSaltSize], uint64_t packetSeq);

// Trunc32(HMAC-SHA256(K_token, src_ip || src_port_be16 || probe_nonce_be64)),
// the first four bytes of the MAC read big-endian. ip is the raw address: 4
// bytes for IPv4, 16 for IPv6.
uint32_t PathToken(const uint8_t tokenKey[kKeySize], const uint8_t* ip, size_t ipLen, uint16_t port,
                   uint64_t probeNonce);

// Remembers the last 128 packet sequence numbers below and including the
// highest one seen. Sequence 0 is never valid (senders count from 1). Check is
// pure; call Accept only after the packet's tag verified, so forged packets
// never move the window.
class ReplayWindow {
 public:
  static constexpr uint64_t kSize = 128;
  bool Check(uint64_t seq) const;
  void Accept(uint64_t seq);
  uint64_t highest() const { return max_; }

 private:
  // bit i of the 128-bit value (bits_[1]:bits_[0]) set: max_ - i was seen.
  uint64_t bits_[2] = {0, 0};
  uint64_t max_ = 0;
};

}  // namespace shs::udp
