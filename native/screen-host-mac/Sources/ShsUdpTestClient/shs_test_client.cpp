// Tests only: screen-host-core's UDP client behind a small C API (see
// include/shs_test_client.h).
#include "shs_test_client.h"

#include <new>

#include "screen_host/udp_session.h"

struct shs_test_client {
  shs::udp::ClientSession session;
  shs_test_client(const uint8_t* secret, uint64_t id) : session(secret, id) {}
};

extern "C" {

shs_test_client* shs_test_client_create(const uint8_t master_secret[32], uint64_t session_id) {
  if (!master_secret) return nullptr;
  return new (std::nothrow) shs_test_client(master_secret, session_id);
}

void shs_test_client_destroy(shs_test_client* client) { delete client; }

size_t shs_test_client_probe(shs_test_client* client, uint64_t probe_nonce, int64_t now_us, uint8_t* out) {
  if (!client || !out) return 0;
  return client->session.MakeProbe(probe_nonce, now_us, out);
}

int shs_test_client_receive(shs_test_client* client, const uint8_t* data, size_t size, int64_t now_us,
                            uint32_t* path_token) {
  if (!client || !data) return 0;
  using E = shs::udp::ClientSession::Event;
  switch (client->session.Receive(data, size, now_us)) {
    case E::kProbeAck:
      if (path_token && client->session.probeAck()) *path_token = client->session.probeAck()->pathToken;
      return 1;
    case E::kShard:
      return 2;
    case E::kHeartbeat:
      return 3;
    default:
      return 0;
  }
}

}  // extern "C"
