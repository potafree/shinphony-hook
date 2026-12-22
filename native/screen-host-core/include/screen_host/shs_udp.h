/* The host side of Engine C UDP media v1 as a C ABI, for hosts that are not
 * written in C++ (the macOS host links it from Swift). One shs_udp_host is
 * one session: it opens the client's datagrams, answers probes, cuts frames
 * into FEC-protected shards, paces them and runs the delay-gradient rate
 * controller. It owns no socket and no clock: the caller passes datagrams in
 * and out and the time in microseconds of a steady clock.
 *
 * Plain C99. No function keeps a pointer it was given after it returns. A
 * handle is not thread-safe; use one thread or a lock per handle. */
#ifndef SCREEN_HOST_SHS_UDP_H
#define SCREEN_HOST_SHS_UDP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SHS_UDP_ABI_VERSION 2
#define SHS_UDP_MAX_DATAGRAM 1200
#define SHS_UDP_KEY_SIZE 32

/* Frame flags (shs_udp_frame.flags). */
#define SHS_UDP_FLAG_KEYFRAME 0x01
#define SHS_UDP_FLAG_REFINE 0x02

/* shs_udp_host_receive results. */
#define SHS_UDP_DROPPED 0   /* malformed, replayed, forged or not for us */
#define SHS_UDP_PROBE 1     /* reply holds the PROBE_ACK for the sender */
#define SHS_UDP_FEEDBACK 2  /* rate, NACKs and keyframe requests applied */
#define SHS_UDP_HEARTBEAT 3

typedef struct shs_udp_host shs_udp_host;

typedef struct shs_udp_config {
  int64_t min_bps;   /* 0 = 500 kbps */
  int64_t max_bps;   /* 0 = 12 Mbps */
  int64_t start_bps; /* 0 = 2 Mbps */
} shs_udp_config;

/* Region and VideoFormat to carry inline in a keyframe (HAS_INLINE_META). */
typedef struct shs_udp_inline_meta {
  uint16_t region_x, region_y, region_w, region_h;
  uint8_t codec; /* 1 HEVC, 2 H.264 */
  uint8_t parameter_set_count;
  const uint8_t* const* parameter_sets;
  const uint16_t* parameter_set_sizes;
} shs_udp_inline_meta;

typedef struct shs_udp_frame {
  uint32_t frame_seq; /* shared with the SSH stream, from 1 */
  uint8_t flags;      /* SHS_UDP_FLAG_* */
  uint16_t format_epoch;
  uint16_t region_epoch;
  uint16_t capture_delta_100us;
  const uint8_t* sample; /* length-prefixed NAL units */
  size_t sample_size;
  const shs_udp_inline_meta* meta; /* NULL: none */
} shs_udp_frame;

typedef struct shs_udp_stats {
  int64_t total_wire_bps;     /* video + FEC on the wire */
  int64_t encoder_target_bps; /* what the encoder should aim for */
  double loss_ewma;           /* 0..1 */
  double queue_delay_ms;
  int refine_boost_allowed;   /* 0 while loss_ewma >= 1% */
  int fallback_requested;     /* no feedback for 600 ms: go back to SSH */
  int path_validated;
  uint32_t queued_packets;
  uint64_t retransmitted;
  uint32_t last_decoded_frame_seq; /* from the newest MEDIA_FEEDBACK (ABI 2) */
} shs_udp_stats;

int shs_udp_abi_version(void);

/* master_secret is the 32 bytes sent in UdpOffer; config may be NULL. NULL on
 * bad arguments or no memory. */
shs_udp_host* shs_udp_host_create(const uint8_t master_secret[SHS_UDP_KEY_SIZE], uint64_t session_id,
                                  const shs_udp_config* config);
/* Zeroes the keys and frees the handle. NULL is ignored. */
void shs_udp_host_destroy(shs_udp_host* host);

/* One datagram from src_ip (4 or 16 bytes) and src_port. On SHS_UDP_PROBE,
 * *reply_size bytes of reply are to be sent back to the same address
 * (reply_cap must be at least SHS_UDP_MAX_DATAGRAM). */
int shs_udp_host_receive(shs_udp_host* host, const uint8_t* data, size_t size, const uint8_t* src_ip,
                         size_t src_ip_size, uint16_t src_port, int64_t now_us, uint8_t* reply, size_t reply_cap,
                         size_t* reply_size);

/* The client's UdpActivate echo. 1 when it matches the newest probe: video
 * may now go to that probe's address (shs_udp_host_peer). */
int shs_udp_host_activate(shs_udp_host* host, uint64_t probe_nonce, uint32_t path_token);
/* Video went back to SSH (UdpDeactivate either way): nothing goes to the
 * peer until the next activation, queued shards are dropped and the feedback
 * watchdog starts over; the keys stay for a later probe (ABI 2). */
void shs_udp_host_deactivate(shs_udp_host* host);
/* The validated peer address; 0 before activation. ip needs 16 bytes. */
int shs_udp_host_peer(const shs_udp_host* host, uint8_t ip[16], size_t* ip_size, uint16_t* port);

/* Queues a frame. 1 on success, 0 before activation or on a bad frame. */
int shs_udp_host_submit_frame(shs_udp_host* host, const shs_udp_frame* frame, int64_t now_us);
/* The next paced datagram for the peer, or 0 when none may leave yet. out
 * needs SHS_UDP_MAX_DATAGRAM bytes. */
size_t shs_udp_host_poll(shs_udp_host* host, int64_t now_us, uint8_t* out, size_t out_cap);
/* When poll can next return a datagram; -1 when nothing is queued. */
int64_t shs_udp_host_next_send_us(shs_udp_host* host, int64_t now_us);
/* A HEARTBEAT datagram; 0 before activation. */
size_t shs_udp_host_heartbeat(shs_udp_host* host, int64_t now_us, uint8_t* out, size_t out_cap);
/* Watchdog; call every few milliseconds. */
void shs_udp_host_tick(shs_udp_host* host, int64_t now_us);
/* 1 once per keyframe the client asked for, rate-limited. */
int shs_udp_host_take_keyframe_request(shs_udp_host* host, int64_t now_us);
void shs_udp_host_stats_get(const shs_udp_host* host, shs_udp_stats* stats);

#ifdef __cplusplus
}
#endif

#endif /* SCREEN_HOST_SHS_UDP_H */
