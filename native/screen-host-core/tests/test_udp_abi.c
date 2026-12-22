/* shs_udp.h from plain C99: create a host session, answer a probe, refuse
 * video before activation, activate, submit a keyframe with inline
 * metadata, drain the pacer and read the stats. The client side is played by
 * the golden datagram from test_vectors/udp_media_v1.json (a PROBE_REQ for
 * session 0123456789abcdef). */
#include <stdio.h>
#include <string.h>

#include "screen_host/shs_udp.h"

static int failures = 0;

#define EXPECT(cond)                                                    \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

static size_t unhex(const char* s, uint8_t* out, size_t cap) {
  size_t n = 0;
  while (s[0] && s[1] && n < cap) {
    out[n++] = (uint8_t)(hexval(s[0]) * 16 + hexval(s[1]));
    s += 2;
  }
  return n;
}

/* xorshift64*, the generator the vectors use for the master secret. */
static void fill(uint64_t seed, uint8_t* out, size_t n) {
  uint64_t s = seed;
  size_t i;
  for (i = 0; i < n; ++i) {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    out[i] = (uint8_t)((s * 0x2545f4914f6cdd1dULL) >> 56);
  }
}

int main(int argc, char** argv) {
  /* PROBE_REQ, generation 1, seq 1, nonce 1122334455667788, from 192.0.2.10:50000. */
  static const char* kProbe =
      "531100010123456789abcdef00000000000000017319aa4be25d8f661a3bc271"
      "23acf96619d2a181f404e2cdbbfc1df092f4830e9ebf6fd70327abb8d0ebdadb"
      "e80cd24174440c9f9207ca90ca27ad63e9b766024cae35958cb55fe14b970e7d"
      "656d73e8";
  uint8_t secret[SHS_UDP_KEY_SIZE];
  uint8_t probe[SHS_UDP_MAX_DATAGRAM];
  uint8_t reply[SHS_UDP_MAX_DATAGRAM];
  uint8_t out[SHS_UDP_MAX_DATAGRAM];
  const uint8_t ip[4] = {192, 0, 2, 10};
  uint8_t peer_ip[16];
  size_t probe_size, reply_size = 0, peer_size = 0, n;
  uint16_t peer_port = 0;
  uint8_t sample[50000];
  const uint8_t vps[] = {0x40, 0x01, 0x0c}, sps[] = {0x42, 0x01, 0x01, 0x01}, pps[] = {0x44, 0x01};
  const uint8_t* sets[3];
  uint16_t sizes[3];
  shs_udp_inline_meta meta;
  shs_udp_frame frame;
  shs_udp_stats stats;
  shs_udp_config config;
  shs_udp_host* host;
  int64_t now = 1000000;
  int packets = 0;
  (void)argc;
  (void)argv;

  EXPECT(shs_udp_abi_version() == SHS_UDP_ABI_VERSION);
  EXPECT(shs_udp_host_create(NULL, 1, NULL) == NULL);
  fill(0x1000, secret, sizeof(secret));
  memset(&config, 0, sizeof(config));
  config.start_bps = 4000000;
  host = shs_udp_host_create(secret, 0x0123456789abcdefULL, &config);
  EXPECT(host != NULL);
  if (!host) return 1;

  memset(sample, 0x5a, sizeof(sample));
  sets[0] = vps;
  sets[1] = sps;
  sets[2] = pps;
  sizes[0] = sizeof(vps);
  sizes[1] = sizeof(sps);
  sizes[2] = sizeof(pps);
  memset(&meta, 0, sizeof(meta));
  meta.region_w = 1920;
  meta.region_h = 1080;
  meta.codec = 1;
  meta.parameter_set_count = 3;
  meta.parameter_sets = sets;
  meta.parameter_set_sizes = sizes;
  memset(&frame, 0, sizeof(frame));
  frame.frame_seq = 1;
  frame.flags = SHS_UDP_FLAG_KEYFRAME;
  frame.format_epoch = 1;
  frame.sample = sample;
  frame.sample_size = sizeof(sample);
  frame.meta = &meta;

  /* Before a probe: no video, no heartbeat. */
  EXPECT(shs_udp_host_submit_frame(host, &frame, now) == 0);
  EXPECT(shs_udp_host_poll(host, now, out, sizeof(out)) == 0);
  EXPECT(shs_udp_host_heartbeat(host, now, out, sizeof(out)) == 0);
  EXPECT(shs_udp_host_next_send_us(host, now) == -1);

  probe_size = unhex(kProbe, probe, sizeof(probe));
  EXPECT(probe_size == 100);
  EXPECT(shs_udp_host_receive(host, probe, probe_size, ip, 4, 50000, now, reply, sizeof(reply), &reply_size) ==
         SHS_UDP_PROBE);
  EXPECT(reply_size == probe_size);
  /* The same probe again is a replay. */
  EXPECT(shs_udp_host_receive(host, probe, probe_size, ip, 4, 50000, now, reply, sizeof(reply), &reply_size) ==
         SHS_UDP_DROPPED);
  /* Garbage and bad arguments. */
  probe[30] ^= 1;
  EXPECT(shs_udp_host_receive(host, probe, probe_size, ip, 4, 50000, now, reply, sizeof(reply), &reply_size) ==
         SHS_UDP_DROPPED);
  EXPECT(shs_udp_host_receive(host, probe, probe_size, ip, 5, 50000, now, reply, sizeof(reply), &reply_size) ==
         SHS_UDP_DROPPED);
  EXPECT(shs_udp_host_receive(NULL, probe, probe_size, ip, 4, 50000, now, reply, sizeof(reply), &reply_size) ==
         SHS_UDP_DROPPED);

  /* The token for 192.0.2.10:50000 and this nonce, from the vectors. */
  EXPECT(shs_udp_host_activate(host, 0x1122334455667788ULL, 0xf643e795U ^ 1u) == 0);
  EXPECT(shs_udp_host_peer(host, peer_ip, &peer_size, &peer_port) == 0);
  EXPECT(shs_udp_host_activate(host, 0x1122334455667788ULL, 0xf643e795U) == 1);
  EXPECT(shs_udp_host_peer(host, peer_ip, &peer_size, &peer_port) == 1);
  EXPECT(peer_size == 4 && memcmp(peer_ip, ip, 4) == 0 && peer_port == 50000);

  EXPECT(shs_udp_host_submit_frame(host, &frame, now) == 1);
  shs_udp_host_stats_get(host, &stats);
  EXPECT(stats.path_validated == 1);
  EXPECT(stats.queued_packets > 44);
  EXPECT(stats.total_wire_bps == 4000000);
  EXPECT(stats.encoder_target_bps < stats.total_wire_bps);
  EXPECT(stats.refine_boost_allowed == 1);
  for (; now < 2000000; now += 1500) {
    int tick = 0;
    while ((n = shs_udp_host_poll(host, now, out, sizeof(out))) != 0) {
      EXPECT(n <= SHS_UDP_MAX_DATAGRAM);
      EXPECT(out[0] == 0x53);
      ++tick;
      ++packets;
    }
    EXPECT(tick <= 8);
    shs_udp_host_tick(host, now);
    if (shs_udp_host_next_send_us(host, now) < 0) break;
  }
  shs_udp_host_stats_get(host, &stats);
  EXPECT(stats.queued_packets == 0);
  EXPECT(packets > 44);
  EXPECT(shs_udp_host_heartbeat(host, now, out, sizeof(out)) == 36 + 16);
  EXPECT(shs_udp_host_take_keyframe_request(host, now) == 0);
  /* No feedback for 600 ms: fall back to SSH. */
  shs_udp_host_tick(host, now + 700000);
  shs_udp_host_stats_get(host, &stats);
  EXPECT(stats.fallback_requested == 1);
  EXPECT(stats.total_wire_bps == 500000);
  /* Back on SSH: nothing more for the peer, the watchdog starts over. */
  shs_udp_host_deactivate(host);
  shs_udp_host_stats_get(host, &stats);
  EXPECT(stats.path_validated == 0 && stats.fallback_requested == 0 && stats.queued_packets == 0);
  EXPECT(shs_udp_host_submit_frame(host, &frame, now) == 0);
  EXPECT(shs_udp_host_poll(host, now, out, sizeof(out)) == 0);
  EXPECT(shs_udp_host_peer(host, peer_ip, &peer_size, &peer_port) == 0);
  shs_udp_host_deactivate(NULL);
  shs_udp_host_destroy(host);
  shs_udp_host_destroy(NULL);
  shs_udp_host_stats_get(NULL, &stats);
  EXPECT(stats.total_wire_bps == 0);

  if (failures) {
    fprintf(stderr, "%d expectation(s) failed\n", failures);
    return 1;
  }
  printf("shs_udp C ABI: %d datagrams paced for a 50 KB keyframe\n", packets);
  return 0;
}
