#include "e2e_probe.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <istream>
#include <ostream>

#include "probe_net.h"
#include "screen_host/protocol.h"
#include "screen_host/video_math.h"

namespace shs::probe {

namespace p = shs::proto;

int64_t NowMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool HostReader::Feed(const uint8_t* data, size_t size, std::vector<HostMessage>* out) {
  if (failed_) return false;
  buffer_.insert(buffer_.end(), data, data + size);
  size_t at = 0;
  while (buffer_.size() - at >= 5) {
    const uint8_t* h = buffer_.data() + at;
    const size_t len = (size_t{h[1]} << 24) | (size_t{h[2]} << 16) | (size_t{h[3]} << 8) | h[4];
    if (len > p::kMaxPayload) {
      failed_ = true;
      buffer_.clear();
      return false;
    }
    if (buffer_.size() - at < 5 + len) break;
    out->push_back(HostMessage{h[0], Bytes(h + 5, h + 5 + len)});
    at += 5 + len;
  }
  buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(at));
  return true;
}

namespace {

uint16_t U16(const Bytes& b, size_t at) { return static_cast<uint16_t>((b[at] << 8) | b[at + 1]); }
uint32_t U32(const Bytes& b, size_t at) {
  return (uint32_t{b[at]} << 24) | (uint32_t{b[at + 1]} << 16) | (uint32_t{b[at + 2]} << 8) | b[at + 3];
}
uint64_t U64(const Bytes& b, size_t at) { return (uint64_t{U32(b, at)} << 32) | U32(b, at + 4); }

Summary Summarize(std::vector<double> values) {
  Summary s;
  s.count = static_cast<int>(values.size());
  if (values.empty()) return s;
  s.p50 = shs::Percentile(values, 50);
  s.p95 = shs::Percentile(values, 95);
  s.max = values.back();  // sorted by Percentile
  return s;
}

uint16_t Clamp16(int v) { return static_cast<uint16_t>(std::clamp(v, 0, 65535)); }

}  // namespace

Result Run(const Options& o) {
  Result r;
  r.port = o.port;
  const int64_t c0 = NowMicros();
  net::Socket s = net::Socket::Connect(o.host, o.port, o.connectTimeoutMs);
  if (!s.valid()) {
    r.step = "connect";
    return r;
  }
  const int64_t t0 = NowMicros();
  r.connectMs = static_cast<double>(t0 - c0) / 1000.0;
  auto msSince = [](int64_t now, int64_t from) { return static_cast<double>(now - from) / 1000.0; };
  bool sendFailed = false;
  auto send = [&](const p::ClientMessage& m) {
    const Bytes b = p::EncodeClient(m);
    if (!s.SendAll(b.data(), b.size())) sendFailed = true;
  };

  const uint16_t maxW = Clamp16(o.maxWidth), maxH = Clamp16(o.maxHeight);
  send(p::Hello{p::kVersion, o.token, maxW, maxH});
  if (o.preset >= 0 || o.maxFps > 0 || o.maxBitsPerSecond > 0) {
    send(p::Settings{static_cast<uint8_t>(std::clamp(o.preset, 0, 255)), o.maxBitsPerSecond,
                     static_cast<uint8_t>(std::clamp(o.maxFps, 0, 255)), maxW, maxH});
  }

  std::ofstream dump;
  if (!o.dumpPath.empty()) dump.open(o.dumpPath, std::ios::binary);
  auto dumpNal = [&](const uint8_t* nal, size_t len) {
    if (!dump.is_open()) return;
    dump.write("\0\0\0\1", 4);
    dump.write(reinterpret_cast<const char*>(nal), static_cast<std::streamsize>(len));
  };

  struct RegionState {
    bool sent = false;
    int64_t askedAt = 0;
  };
  std::vector<RegionState> regionState(o.regions.size());
  r.regions.resize(o.regions.size());
  for (size_t i = 0; i < o.regions.size(); ++i) r.regions[i].asked = o.regions[i];

  const int64_t end = t0 + static_cast<int64_t>(o.seconds * 1e6);
  const int64_t pingEvery = int64_t{std::max(10, o.pingMs)} * 1000;
  int64_t nextPing = t0;
  std::vector<double> latency, gaps, pongs;
  int64_t firstArrival = -1, lastArrival = -1;
  bool paused = false, pauseDone = false;
  int64_t pausedAt = -1, resumedAt = -1;
  bool keyframeAsked = false, keyframeWait = false;
  int64_t keyframeAskedAt = 0;
  int pointerState = 0;  // 0 not yet, 1 sent to the centre, 2 sent back, 3 done
  int origX = -1, origY = -1;
  int64_t pointerSentAt = 0;
  bool byeSeen = false, closed = false, protocolError = false;
  HostReader reader;
  std::vector<uint8_t> buf(64 * 1024);

  while (!byeSeen && !closed && !protocolError && !sendFailed) {
    const int64_t now = NowMicros();
    if (now >= end) break;
    const double t = msSince(now, t0);
    if (!paused && now >= nextPing) {
      send(p::Ping{static_cast<uint64_t>(now)});
      ++r.pings;
      nextPing = std::max(nextPing + pingEvery, now + pingEvery / 2);
    }
    if (o.keyframeAt >= 0 && !keyframeAsked && t >= o.keyframeAt * 1000) {
      send(p::KeyframeRequest{});
      keyframeAsked = keyframeWait = true;
      keyframeAskedAt = now;
    }
    for (size_t i = 0; i < o.regions.size(); ++i) {
      if (regionState[i].sent || t < o.regions[i].atSeconds * 1000) continue;
      const RegionStep& g = o.regions[i];
      send(p::RegionRequest{g.x, g.y, g.width, g.height});
      regionState[i] = {true, now};
      r.regions[i].askedMs = t;
    }
    if (o.pauseAt >= 0 && !paused && !pauseDone && t >= o.pauseAt * 1000) {
      send(p::Pause{});
      paused = r.paused = true;
      pausedAt = now;
    }
    if (paused && t >= (o.pauseAt + o.pauseFor) * 1000) {
      send(p::Resume{});
      paused = false;
      pauseDone = true;
      resumedAt = now;
      nextPing = now;
    }
    if (o.pointerAt >= 0 && pointerState == 0 && t >= o.pointerAt * 1000 && r.cursorX >= 0 && r.width > 0) {
      origX = r.cursorX;
      origY = r.cursorY;
      send(p::Pointer{Clamp16(r.width / 2), Clamp16(r.height / 2), 0});
      pointerState = 1;
      pointerSentAt = now;
      r.pointerSent = true;
    }
    if (o.clipboardAt >= 0 && !r.clipboardSent && t >= o.clipboardAt * 1000) {
      send(p::Clipboard{o.clipboardText});
      r.clipboardSent = true;
    }

    const int waitMs = static_cast<int>(std::clamp<int64_t>((end - now) / 1000, 1, 5));
    const int n = s.Recv(buf.data(), buf.size(), waitMs);
    if (n == -1) continue;
    if (n <= 0) {
      closed = true;
      break;
    }
    const int64_t arrival = NowMicros();
    const double at = msSince(arrival, t0);
    std::vector<HostMessage> msgs;
    if (!reader.Feed(buf.data(), static_cast<size_t>(n), &msgs)) protocolError = true;
    for (const HostMessage& m : msgs) {
      const Bytes& pl = m.payload;
      ++r.types[m.type];
      switch (m.type) {
        case 0x86:  // Accepted
          if (r.acceptedMs < 0) r.acceptedMs = at;
          break;
        case 0x80:  // Welcome
          if (pl.size() >= 7) {
            r.width = U16(pl, 2);
            r.height = U16(pl, 4);
            r.codec = pl[6];
            if (r.welcomeMs < 0) r.welcomeMs = at;
          }
          break;
        case 0x81:  // Pong
          if (pl.size() == 8) pongs.push_back(static_cast<double>(arrival - static_cast<int64_t>(U64(pl, 0))) / 1000.0);
          break;
        case 0x82:  // VideoFormat
          if (pl.size() >= 2) {
            size_t i = 2;
            for (int k = 0; k < pl[1] && i + 2 <= pl.size(); ++k) {
              const size_t l = U16(pl, i);
              if (i + 2 + l > pl.size()) break;
              dumpNal(&pl[i + 2], l);
              i += 2 + l;
            }
          }
          break;
        case 0x83: {  // VideoFrame
          if (pl.size() < 9) break;
          const int64_t capture = static_cast<int64_t>(U64(pl, 0));
          const bool key = pl[8] & 1;
          ++r.frames;
          r.keyframes += key ? 1 : 0;
          r.videoBytes += pl.size() - 9;
          latency.push_back(static_cast<double>(arrival - capture) / 1000.0);
          if (lastArrival >= 0) {
            const double gap = static_cast<double>(arrival - lastArrival) / 1000.0;
            gaps.push_back(gap);
            r.gapsOver100Ms += gap > 100 ? 1 : 0;
            r.gapsOver500Ms += gap > 500 ? 1 : 0;
          }
          if (firstArrival < 0) {
            firstArrival = arrival;
            r.firstFrameMs = at;
          }
          lastArrival = arrival;
          if (pausedAt >= 0 && arrival >= pausedAt + 250'000 && (resumedAt < 0 || arrival < resumedAt)) {
            r.bytesWhilePaused += pl.size() - 9;
          }
          if (key) {
            if (resumedAt >= 0 && r.resumeKeyframeMs < 0) r.resumeKeyframeMs = msSince(arrival, resumedAt);
            if (keyframeWait) {
              r.requestedKeyframeMs = msSince(arrival, keyframeAskedAt);
              keyframeWait = false;
            }
            for (size_t i = 0; i < r.regions.size(); ++i) {
              if (r.regions[i].regionMs >= 0 && r.regions[i].keyframeMs < 0) {
                r.regions[i].keyframeMs = msSince(arrival, regionState[i].askedAt);
              }
            }
          }
          size_t i = 9;
          while (dump.is_open() && i + 4 <= pl.size()) {
            const size_t l = U32(pl, i);
            if (i + 4 + l > pl.size()) break;
            dumpNal(&pl[i + 4], l);
            i += 4 + l;
          }
          break;
        }
        case 0x84:  // Clipboard
          ++r.hostClipboards;
          break;
        case 0x85:  // Stats
          if (pl.size() >= 4) r.targetMbps = U32(pl, 0) / 1e6;
          break;
        case 0x87:  // Cursor
          if (pl.size() == 5) {
            r.cursorX = U16(pl, 0);
            r.cursorY = U16(pl, 2);
            const int cx = r.width / 2, cy = r.height / 2;
            if (pointerState == 1 && std::abs(r.cursorX - cx) <= 2 && std::abs(r.cursorY - cy) <= 2) {
              r.pointerToCentreMs = msSince(arrival, pointerSentAt);
              pointerState = 2;
              pointerSentAt = arrival;
              send(p::Pointer{Clamp16(origX), Clamp16(origY), 0});
            } else if (pointerState == 2 && std::abs(r.cursorX - origX) <= 2 && std::abs(r.cursorY - origY) <= 2) {
              r.pointerBackMs = msSince(arrival, pointerSentAt);
              pointerState = 3;
              r.pointerDone = true;
            }
          }
          break;
        case 0x8A:  // Timing
          if (pl.size() == 19) {
            r.haveTiming = true;
            r.captureToEncodedUs = U32(pl, 0);
            r.encodedToSentUs = U32(pl, 4);
            r.framesSent = U32(pl, 11);
            r.pictures = U32(pl, 15);
          }
          break;
        case 0x8B:  // Region: answers the oldest request not answered yet
          if (pl.size() == 8) {
            for (size_t i = 0; i < r.regions.size(); ++i) {
              if (!regionState[i].sent || r.regions[i].regionMs >= 0) continue;
              r.regions[i].regionMs = msSince(arrival, regionState[i].askedAt);
              for (int k = 0; k < 4; ++k) r.regions[i].told[k] = U16(pl, 2 * static_cast<size_t>(k));
              break;
            }
          }
          break;
        case 0x8C:  // InputBlocked
          if (pl.size() == 1) r.inputBlocked = pl[0];
          break;
        case 0x8E:  // DesktopState
          if (!pl.empty()) r.desktopState = pl[0];
          break;
        case 0x8F:  // Bye
          byeSeen = true;
          r.bye = pl.empty() ? 0 : pl[0];
          if (pl.size() > 1) r.byeDetail.assign(pl.begin() + 1, pl.end());
          break;
        default:
          break;
      }
    }
  }
  const int64_t finished = NowMicros();
  s.Close();
  r.seconds = static_cast<double>(finished - t0) / 1e6;

  if (r.frames >= 2 && lastArrival > firstArrival) {
    r.fps = (r.frames - 1) / (static_cast<double>(lastArrival - firstArrival) / 1e6);
  }
  if (firstArrival >= 0 && finished > firstArrival) {
    r.mbps = static_cast<double>(r.videoBytes) * 8 / (static_cast<double>(finished - firstArrival) / 1e6) / 1e6;
  }
  if (!latency.empty()) {
    const double lowest = *std::min_element(latency.begin(), latency.end());
    std::vector<double> sorted = latency;
    const double median = shs::Percentile(sorted, 50);
    // A stamp after the arrival, or an hour old: not this machine's clock.
    if (lowest < -1.0 || median > 60'000) {
      r.clock = "unaligned";
      for (double& v : latency) v -= lowest;
    } else {
      r.clock = "shared";
    }
  }
  r.captureToArrived = Summarize(latency);
  r.frameGaps = Summarize(gaps);
  r.pong = Summarize(pongs);

  if (byeSeen) r.step = "bye";
  else if (protocolError) r.step = "protocol";
  else if (closed || sendFailed) r.step = "closed";
  else if (r.acceptedMs < 0) r.step = "accepted";
  r.ok = r.step.empty();
  return r;
}

namespace {

class Json {
 public:
  Json& Key(const char* k) {
    Sep();
    s_ += '"';
    s_ += k;
    s_ += "\":";
    fresh_ = true;
    return *this;
  }
  Json& Bool(bool v) { return Raw(v ? "true" : "false"); }
  Json& Int(long long v) { return Raw(std::to_string(v)); }
  Json& Num(double v, int decimals = 1) {
    if (!std::isfinite(v)) return Raw("null");
    char b[64];
    std::snprintf(b, sizeof b, "%.*f", decimals, v);
    return Raw(b);
  }
  Json& Str(const std::string& v) {
    Sep();
    s_ += '"';
    for (unsigned char c : v) {
      switch (c) {
        case '"': s_ += "\\\""; break;
        case '\\': s_ += "\\\\"; break;
        case '\n': s_ += "\\n"; break;
        case '\r': s_ += "\\r"; break;
        case '\t': s_ += "\\t"; break;
        default:
          if (c < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            s_ += b;
          } else {
            s_ += static_cast<char>(c);
          }
      }
    }
    s_ += '"';
    return *this;
  }
  Json& Open(char c) {
    Sep();
    s_ += c;
    fresh_ = true;
    return *this;
  }
  Json& Close(char c) {
    s_ += c;
    fresh_ = false;
    return *this;
  }
  Json& Sum(const Summary& v) {
    Open('{');
    Key("n").Int(v.count).Key("p50").Num(v.p50).Key("p95").Num(v.p95).Key("max").Num(v.max);
    return Close('}');
  }
  const std::string& str() const { return s_; }

 private:
  void Sep() {
    if (!fresh_ && !s_.empty()) s_ += ',';
    fresh_ = false;
  }
  Json& Raw(const std::string& v) {
    Sep();
    s_ += v;
    return *this;
  }
  std::string s_;
  bool fresh_ = true;
};

}  // namespace

std::string ToJson(const Result& r) {
  Json j;
  j.Open('{');
  j.Key("ok").Bool(r.ok);
  if (!r.step.empty()) j.Key("step").Str(r.step);
  j.Key("port").Int(r.port);
  j.Key("connectMs").Num(r.connectMs).Key("acceptedMs").Num(r.acceptedMs).Key("welcomeMs").Num(r.welcomeMs);
  j.Key("firstFrameMs").Num(r.firstFrameMs);
  j.Key("width").Int(r.width).Key("height").Int(r.height).Key("codec").Int(r.codec);
  j.Key("seconds").Num(r.seconds, 2).Key("frames").Int(r.frames).Key("keyframes").Int(r.keyframes);
  j.Key("fps").Num(r.fps).Key("mbps").Num(r.mbps, 2).Key("videoBytes").Int(static_cast<long long>(r.videoBytes));
  j.Key("clock").Str(r.clock);
  j.Key("captureToArrivedMs").Sum(r.captureToArrived);
  j.Key("frameGapsMs").Sum(r.frameGaps);
  j.Key("gapsOver100Ms").Int(r.gapsOver100Ms).Key("gapsOver500Ms").Int(r.gapsOver500Ms);
  j.Key("pings").Int(r.pings).Key("pongMs").Sum(r.pong);
  j.Key("targetMbps").Num(r.targetMbps, 2);
  j.Key("timing");
  if (r.haveTiming) {
    j.Open('{');
    j.Key("captureToEncodedUs").Int(r.captureToEncodedUs).Key("encodedToSentUs").Int(r.encodedToSentUs);
    j.Key("framesSent").Int(r.framesSent).Key("pictures").Int(r.pictures);
    j.Close('}');
  } else {
    j.Bool(false);
  }
  j.Key("pause").Open('{');
  j.Key("paused").Bool(r.paused).Key("bytesWhilePaused").Int(static_cast<long long>(r.bytesWhilePaused));
  j.Key("resumeKeyframeMs").Num(r.resumeKeyframeMs).Close('}');
  j.Key("requestedKeyframeMs").Num(r.requestedKeyframeMs);
  j.Key("pointer").Open('{');
  j.Key("sent").Bool(r.pointerSent).Key("done").Bool(r.pointerDone);
  j.Key("toCentreMs").Num(r.pointerToCentreMs).Key("backMs").Num(r.pointerBackMs);
  j.Key("cursor").Open('[').Int(r.cursorX).Int(r.cursorY).Close(']').Close('}');
  j.Key("clipboard").Open('{');
  j.Key("sent").Bool(r.clipboardSent).Key("hostMessages").Int(r.hostClipboards).Close('}');
  j.Key("regions").Open('[');
  for (const RegionResult& g : r.regions) {
    j.Open('{');
    j.Key("asked").Open('[').Int(g.asked.x).Int(g.asked.y).Int(g.asked.width).Int(g.asked.height).Close(']');
    j.Key("askedAtMs").Num(g.askedMs);
    j.Key("region").Open('[').Int(g.told[0]).Int(g.told[1]).Int(g.told[2]).Int(g.told[3]).Close(']');
    j.Key("regionMs").Num(g.regionMs).Key("keyframeMs").Num(g.keyframeMs);
    j.Close('}');
  }
  j.Close(']');
  j.Key("desktopState").Int(r.desktopState).Key("inputBlocked").Int(r.inputBlocked);
  j.Key("bye").Int(r.bye);
  if (!r.byeDetail.empty()) j.Key("byeDetail").Str(r.byeDetail);
  j.Key("types").Open('{');
  for (const auto& [type, count] : r.types) {
    char k[8];
    std::snprintf(k, sizeof k, "0x%02X", type);
    j.Key(k).Int(count);
  }
  j.Close('}');
  j.Close('}');
  return j.str();
}

namespace {

constexpr const char* kUsage =
    "usage: screen_e2e_probe --port N (--token-stdin | --token-file FILE) [options]\n"
    "  --host IPV4            host address (default 127.0.0.1)\n"
    "  --seconds S            how long to run (default 5)\n"
    "  --max WxH              Hello/Settings max picture size (0x0 = none)\n"
    "  --fps N                Settings max fps\n"
    "  --preset N             Settings preset (0 Auto, 1 Best, 2 Data saver)\n"
    "  --mbps X               Settings max bit rate\n"
    "  --ping-ms N            ping interval (default 1000)\n"
    "  --keyframe-at S        send KeyframeRequest at S seconds\n"
    "  --pause-at S           send Pause at S seconds ...\n"
    "  --pause-for S          ... and Resume S seconds later (default 2)\n"
    "  --pointer-at S         move the pointer (no buttons) to the centre and back\n"
    "  --clipboard-at S TEXT  send Clipboard TEXT (sets the host's clipboard)\n"
    "  --region-at S X,Y,W,H  send RegionRequest (W 0: the whole picture); repeatable\n"
    "  --dump FILE            write the video as an Annex B stream\n"
    "The token never goes on the command line. Prints one JSON line; exit 0 ok,\n"
    "1 the run failed, 2 usage.\n";

bool ParseDouble(const std::string& s, double* out) {
  if (s.empty()) return false;
  char* end = nullptr;
  const double v = std::strtod(s.c_str(), &end);
  if (*end != '\0' || !std::isfinite(v) || v < 0) return false;
  *out = v;
  return true;
}

bool ParseInt(const std::string& s, int* out, long lo = 0, long hi = 65535) {
  if (s.empty()) return false;
  char* end = nullptr;
  const long v = std::strtol(s.c_str(), &end, 10);
  if (*end != '\0' || v < lo || v > hi) return false;
  *out = static_cast<int>(v);
  return true;
}

bool ParseSize(const std::string& s, int* w, int* h) {
  const size_t x = s.find('x');
  return x != std::string::npos && ParseInt(s.substr(0, x), w) && ParseInt(s.substr(x + 1), h);
}

bool ParseRect(const std::string& s, RegionStep* r) {
  int v[4];
  size_t from = 0;
  for (int k = 0; k < 4; ++k) {
    const size_t comma = k < 3 ? s.find(',', from) : s.size();
    if (comma == std::string::npos || !ParseInt(s.substr(from, comma - from), &v[k])) return false;
    from = comma + 1;
  }
  r->x = static_cast<uint16_t>(v[0]);
  r->y = static_cast<uint16_t>(v[1]);
  r->width = static_cast<uint16_t>(v[2]);
  r->height = static_cast<uint16_t>(v[3]);
  return true;
}

std::string FirstLine(std::istream& in) {
  std::string line;
  std::getline(in, line);
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
  return line;
}

}  // namespace

int Main(int argc, const char* const* argv, std::istream& in, std::ostream& out, std::ostream& err) {
  Options o;
  bool tokenStdin = false;
  std::string tokenFile, bad;
  for (int i = 1; i < argc && bad.empty(); ++i) {
    const std::string a = argv[i];
    auto next = [&](std::string* v) {
      if (i + 1 >= argc) return false;
      *v = argv[++i];
      return true;
    };
    std::string v, v2;
    double d = 0;
    if (a == "--help" || a == "-h") {
      out << kUsage;
      return 0;
    } else if (a == "--host") {
      if (!next(&o.host)) bad = a;
    } else if (a == "--port") {
      if (!next(&v) || !ParseInt(v, &o.port, 1, 65535)) bad = a;
    } else if (a == "--token-stdin") {
      tokenStdin = true;
    } else if (a == "--token-file") {
      if (!next(&tokenFile)) bad = a;
    } else if (a == "--seconds") {
      if (!next(&v) || !ParseDouble(v, &o.seconds)) bad = a;
    } else if (a == "--max") {
      if (!next(&v) || !ParseSize(v, &o.maxWidth, &o.maxHeight)) bad = a;
    } else if (a == "--fps") {
      if (!next(&v) || !ParseInt(v, &o.maxFps, 0, 255)) bad = a;
    } else if (a == "--preset") {
      if (!next(&v) || !ParseInt(v, &o.preset, 0, 255)) bad = a;
    } else if (a == "--mbps") {
      if (!next(&v) || !ParseDouble(v, &d) || d * 1e6 > 4e9) bad = a;
      else o.maxBitsPerSecond = static_cast<uint32_t>(d * 1e6);
    } else if (a == "--ping-ms") {
      if (!next(&v) || !ParseInt(v, &o.pingMs, 10, 600000)) bad = a;
    } else if (a == "--keyframe-at") {
      if (!next(&v) || !ParseDouble(v, &o.keyframeAt)) bad = a;
    } else if (a == "--pause-at") {
      if (!next(&v) || !ParseDouble(v, &o.pauseAt)) bad = a;
    } else if (a == "--pause-for") {
      if (!next(&v) || !ParseDouble(v, &o.pauseFor)) bad = a;
    } else if (a == "--pointer-at") {
      if (!next(&v) || !ParseDouble(v, &o.pointerAt)) bad = a;
    } else if (a == "--clipboard-at") {
      if (!next(&v) || !ParseDouble(v, &o.clipboardAt) || !next(&o.clipboardText)) bad = a;
    } else if (a == "--region-at") {
      RegionStep g;
      if (!next(&v) || !ParseDouble(v, &g.atSeconds) || !next(&v2) || !ParseRect(v2, &g)) bad = a;
      else o.regions.push_back(g);
    } else if (a == "--dump") {
      if (!next(&o.dumpPath)) bad = a;
    } else {
      bad = a;
    }
  }
  if (bad.empty()) {
    if (tokenStdin) {
      o.token = FirstLine(in);
    } else if (!tokenFile.empty()) {
      std::ifstream f(tokenFile, std::ios::binary);
      if (!f) bad = "--token-file (cannot read it)";
      else o.token = FirstLine(f);
    }
    if (bad.empty() && o.port == 0) bad = "--port (missing)";
    if (bad.empty() && o.token.empty()) bad = "the token (--token-stdin or --token-file)";
  }
  if (!bad.empty()) {
    err << "screen_e2e_probe: bad or missing " << bad << "\n" << kUsage;
    Result r;
    r.step = "usage";
    r.port = o.port;
    out << ToJson(r) << "\n";
    return 2;
  }
  const Result r = Run(o);
  out << ToJson(r) << "\n";
  return r.ok ? 0 : 1;
}

}  // namespace shs::probe
