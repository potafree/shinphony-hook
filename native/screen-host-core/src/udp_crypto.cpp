// Not implemented yet.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif
#include "screen_host/udp_crypto.h"

namespace shs::udp {

void SecureZero(void*, size_t) {}
bool ConstantTimeEqual(const uint8_t*, const uint8_t*, size_t) { return false; }
void ChaCha20Block(const uint8_t[kKeySize], uint32_t, const uint8_t[kNonceSize], uint8_t[64]) {}
void ChaCha20Xor(const uint8_t[kKeySize], uint32_t, const uint8_t[kNonceSize], const uint8_t*, uint8_t*, size_t) {}
void Poly1305(const uint8_t[32], const uint8_t*, size_t, uint8_t[kTagSize]) {}
void AeadSeal(const uint8_t[kKeySize], const uint8_t[kNonceSize], const uint8_t*, size_t, const uint8_t*, size_t,
              uint8_t*) {}
bool AeadOpen(const uint8_t[kKeySize], const uint8_t[kNonceSize], const uint8_t*, size_t, const uint8_t*, size_t,
              uint8_t*) {
  return false;
}
Sha256::Sha256() : h_{} , buf_{} {}
void Sha256::Block(const uint8_t*) { h_[0] = buf_[0] = 0; bufLen_ = 0; total_ = 0; }
void Sha256::Update(const uint8_t*, size_t) {}
void Sha256::Final(uint8_t[kSha256Size]) {}
std::array<uint8_t, kSha256Size> Sha256::Hash(const uint8_t*, size_t) { return {}; }
void HmacSha256(const uint8_t*, size_t, const uint8_t*, size_t, uint8_t[kSha256Size]) {}
void HkdfExtract(const uint8_t*, size_t, const uint8_t*, size_t, uint8_t[kSha256Size]) {}
void HkdfExpand(const uint8_t[kSha256Size], const uint8_t*, size_t, uint8_t*, size_t) {}
SessionKeys DeriveSessionKeys(const uint8_t[kKeySize], uint64_t) { return SessionKeys{}; }
std::array<uint8_t, kNonceSize> MakeNonce(const uint8_t[kSaltSize], uint64_t) { return {}; }
uint32_t PathToken(const uint8_t[kKeySize], const uint8_t*, size_t, uint16_t, uint64_t) { return 0; }
bool ReplayWindow::Check(uint64_t) const { return bits_[0] == 1 && false; }
void ReplayWindow::Accept(uint64_t) {}

}  // namespace shs::udp
