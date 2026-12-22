// A host and a client UDP media session joined by the probe handshake, for
// the simulated-network tests. Addresses are documentation addresses.
#pragma once

#include <cstdint>
#include <vector>

#include "screen_host/udp_session.h"
#include "udp_test_util.h"

namespace shs_test {

inline shs::udp::Endpoint ClientEndpoint() {
  shs::udp::Endpoint e;
  e.ip[0] = 198;
  e.ip[1] = 51;
  e.ip[2] = 100;
  e.ip[3] = 23;
  e.ipLen = 4;
  e.port = 50123;
  return e;
}

// Probe, ack and activate. True when the host ends up with a validated path.
inline bool Handshake(shs::udp::HostSession& host, shs::udp::ClientSession& client, int64_t hostNow,
                      int64_t clientNow) {
  uint8_t probe[shs::udp::kMaxDatagram];
  const size_t n = client.MakeProbe(0xabcdef0123456789ull, clientNow, probe);
  std::vector<uint8_t> reply;
  if (host.Receive(probe, n, ClientEndpoint(), hostNow, &reply) != shs::udp::HostSession::Event::kProbe) return false;
  if (reply.size() != n) return false;  // never more bytes back than came in
  if (client.Receive(reply.data(), reply.size(), clientNow) != shs::udp::ClientSession::Event::kProbeAck) return false;
  const auto& ack = client.probeAck();
  return ack && host.Activate(ack->probeNonce, ack->pathToken) && host.pathValidated();
}

inline std::vector<uint8_t> MasterSecret() { return Rng(0x5ec2e7).Fill(32); }

// Frame content that depends only on the frame number, so the receiver can
// tell a correct frame from a corrupted one.
inline std::vector<uint8_t> FrameBytes(uint32_t seq, size_t n) {
  Rng r(0xf00d0000ull + seq);
  return r.Fill(n);
}

}  // namespace shs_test
