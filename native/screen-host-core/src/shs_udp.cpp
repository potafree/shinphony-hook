// Not implemented yet.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif
#include "screen_host/shs_udp.h"

extern "C" {

int shs_udp_abi_version(void) { return 0; }
shs_udp_host* shs_udp_host_create(const uint8_t*, uint64_t, const shs_udp_config*) { return nullptr; }
void shs_udp_host_destroy(shs_udp_host*) {}
int shs_udp_host_receive(shs_udp_host*, const uint8_t*, size_t, const uint8_t*, size_t, uint16_t, int64_t, uint8_t*,
                         size_t, size_t*) {
  return SHS_UDP_DROPPED;
}
int shs_udp_host_activate(shs_udp_host*, uint64_t, uint32_t) { return 0; }
int shs_udp_host_peer(const shs_udp_host*, uint8_t*, size_t*, uint16_t*) { return 0; }
int shs_udp_host_submit_frame(shs_udp_host*, const shs_udp_frame*, int64_t) { return 0; }
size_t shs_udp_host_poll(shs_udp_host*, int64_t, uint8_t*, size_t) { return 0; }
int64_t shs_udp_host_next_send_us(shs_udp_host*, int64_t) { return -1; }
size_t shs_udp_host_heartbeat(shs_udp_host*, int64_t, uint8_t*, size_t) { return 0; }
void shs_udp_host_tick(shs_udp_host*, int64_t) {}
int shs_udp_host_take_keyframe_request(shs_udp_host*, int64_t) { return 0; }
void shs_udp_host_stats_get(const shs_udp_host*, shs_udp_stats*) {}

}  // extern "C"
