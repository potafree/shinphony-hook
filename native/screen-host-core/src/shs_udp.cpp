// C ABI over shs::udp::HostSession. Nothing may throw across it.
#include "screen_host/shs_udp.h"

#include <cstring>
#include <new>

#include "screen_host/udp_session.h"

struct shs_udp_host {
  shs::udp::HostSession session;
  shs_udp_host(const uint8_t* secret, uint64_t id, shs::udp::UdpRateConfig cfg) : session(secret, id, cfg) {}
};

extern "C" {

int shs_udp_abi_version(void) { return SHS_UDP_ABI_VERSION; }

shs_udp_host* shs_udp_host_create(const uint8_t master_secret[SHS_UDP_KEY_SIZE], uint64_t session_id,
                                  const shs_udp_config* config) {
  if (!master_secret) return nullptr;
  shs::udp::UdpRateConfig cfg;
  if (config) {
    if (config->min_bps > 0) cfg.minBps = config->min_bps;
    if (config->max_bps > 0) cfg.maxBps = config->max_bps;
    if (config->start_bps > 0) cfg.startBps = config->start_bps;
  }
  try {
    return new shs_udp_host(master_secret, session_id, cfg);
  } catch (...) {
    return nullptr;
  }
}

void shs_udp_host_destroy(shs_udp_host* host) { delete host; }

int shs_udp_host_receive(shs_udp_host* host, const uint8_t* data, size_t size, const uint8_t* src_ip,
                         size_t src_ip_size, uint16_t src_port, int64_t now_us, uint8_t* reply, size_t reply_cap,
                         size_t* reply_size) {
  if (reply_size) *reply_size = 0;
  if (!host || !data || !src_ip || (src_ip_size != 4 && src_ip_size != 16)) return SHS_UDP_DROPPED;
  try {
    shs::udp::Endpoint from;
    std::memcpy(from.ip.data(), src_ip, src_ip_size);
    from.ipLen = static_cast<uint8_t>(src_ip_size);
    from.port = src_port;
    std::vector<uint8_t> out;
    const auto ev = host->session.Receive(data, size, from, now_us, &out);
    switch (ev) {
      case shs::udp::HostSession::Event::kProbe:
        if (!reply || !reply_size || reply_cap < out.size()) return SHS_UDP_DROPPED;
        std::memcpy(reply, out.data(), out.size());
        *reply_size = out.size();
        return SHS_UDP_PROBE;
      case shs::udp::HostSession::Event::kFeedback:
        return SHS_UDP_FEEDBACK;
      case shs::udp::HostSession::Event::kHeartbeat:
        return SHS_UDP_HEARTBEAT;
      default:
        return SHS_UDP_DROPPED;
    }
  } catch (...) {
    return SHS_UDP_DROPPED;
  }
}

int shs_udp_host_activate(shs_udp_host* host, uint64_t probe_nonce, uint32_t path_token) {
  return host && host->session.Activate(probe_nonce, path_token) ? 1 : 0;
}

void shs_udp_host_deactivate(shs_udp_host* host) {
  if (host) host->session.Deactivate();
}

int shs_udp_host_peer(const shs_udp_host* host, uint8_t ip[16], size_t* ip_size, uint16_t* port) {
  if (!host || !host->session.pathValidated()) return 0;
  const auto& p = host->session.peer();
  if (ip) std::memcpy(ip, p.ip.data(), p.ipLen);
  if (ip_size) *ip_size = p.ipLen;
  if (port) *port = p.port;
  return 1;
}

int shs_udp_host_submit_frame(shs_udp_host* host, const shs_udp_frame* frame, int64_t now_us) {
  if (!host || !frame || (!frame->sample && frame->sample_size)) return 0;
  try {
    shs::udp::FrameInfo info;
    info.frameSeq = frame->frame_seq;
    info.flags = static_cast<uint8_t>(frame->flags & (SHS_UDP_FLAG_KEYFRAME | SHS_UDP_FLAG_REFINE));
    info.formatEpoch = frame->format_epoch;
    info.regionEpoch = frame->region_epoch;
    info.captureDelta100us = frame->capture_delta_100us;
    std::vector<uint8_t> envelope;
    if (frame->meta) {
      const auto* m = frame->meta;
      if (m->parameter_set_count && (!m->parameter_sets || !m->parameter_set_sizes)) return 0;
      shs::udp::InlineMeta meta;
      meta.regionX = m->region_x;
      meta.regionY = m->region_y;
      meta.regionW = m->region_w;
      meta.regionH = m->region_h;
      meta.codec = m->codec;
      for (uint8_t i = 0; i < m->parameter_set_count; ++i) {
        const uint8_t* ps = m->parameter_sets[i];
        const uint16_t n = m->parameter_set_sizes[i];
        if (!ps && n) return 0;
        meta.parameterSets.emplace_back(ps, ps + n);
      }
      info.flags |= shs::udp::kFlagInlineMeta;
      envelope = shs::udp::BuildFrameEnvelope(&meta, frame->sample, frame->sample_size);
    } else {
      envelope = shs::udp::BuildFrameEnvelope(nullptr, frame->sample, frame->sample_size);
    }
    return host->session.SubmitFrame(info, envelope.data(), envelope.size(), now_us) ? 1 : 0;
  } catch (...) {
    return 0;
  }
}

size_t shs_udp_host_poll(shs_udp_host* host, int64_t now_us, uint8_t* out, size_t out_cap) {
  if (!host || !out || out_cap < SHS_UDP_MAX_DATAGRAM) return 0;
  try {
    return host->session.Poll(now_us, out);
  } catch (...) {
    return 0;
  }
}

int64_t shs_udp_host_next_send_us(shs_udp_host* host, int64_t now_us) {
  return host ? host->session.NextSendUs(now_us) : -1;
}

size_t shs_udp_host_heartbeat(shs_udp_host* host, int64_t now_us, uint8_t* out, size_t out_cap) {
  if (!host || !out || out_cap < SHS_UDP_MAX_DATAGRAM) return 0;
  try {
    return host->session.MakeHeartbeat(now_us, out);
  } catch (...) {
    return 0;
  }
}

void shs_udp_host_tick(shs_udp_host* host, int64_t now_us) {
  if (host) host->session.Tick(now_us);
}

int shs_udp_host_take_keyframe_request(shs_udp_host* host, int64_t now_us) {
  return host && host->session.TakeKeyframeRequest(now_us) ? 1 : 0;
}

void shs_udp_host_stats_get(const shs_udp_host* host, shs_udp_stats* stats) {
  if (!stats) return;
  std::memset(stats, 0, sizeof(*stats));
  if (!host) return;
  const auto& rate = host->session.rate();
  stats->total_wire_bps = rate.totalWireBps();
  stats->encoder_target_bps = rate.encoderTargetBps();
  stats->loss_ewma = rate.lossEwma();
  stats->queue_delay_ms = rate.queueDelayMs();
  stats->refine_boost_allowed = rate.refineBoostAllowed() ? 1 : 0;
  stats->fallback_requested = rate.fallbackRequested() ? 1 : 0;
  stats->path_validated = host->session.pathValidated() ? 1 : 0;
  stats->queued_packets = static_cast<uint32_t>(host->session.pacer().queued());
  stats->retransmitted = host->session.retransmitted();
  stats->last_decoded_frame_seq = host->session.lastDecodedFrameSeq();
}

}  // extern "C"
