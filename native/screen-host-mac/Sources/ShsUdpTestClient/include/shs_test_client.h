/* The client side of UDP media v1 (screen-host-core's shs::udp::ClientSession)
 * as a small C API, for the macOS host's tests only: it probes, opens what
 * the host sends and reports the path token. Not shipped in the Hook App. */
#ifndef SHS_TEST_CLIENT_H
#define SHS_TEST_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct shs_test_client shs_test_client;

shs_test_client* shs_test_client_create(const uint8_t master_secret[32], uint64_t session_id);
void shs_test_client_destroy(shs_test_client* client);
/* A PROBE_REQ into out (1200 bytes); its size. */
size_t shs_test_client_probe(shs_test_client* client, uint64_t probe_nonce, int64_t now_us, uint8_t* out);
/* 0 dropped, 1 PROBE_ACK (*path_token set), 2 a video or FEC shard,
 * 3 a heartbeat. */
int shs_test_client_receive(shs_test_client* client, const uint8_t* data, size_t size, int64_t now_us,
                            uint32_t* path_token);

#ifdef __cplusplus
}
#endif

#endif
