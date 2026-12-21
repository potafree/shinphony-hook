// screen_host_bench: frames from a synthetic pattern (or the portal's
// screen cast) -> convert/scale -> encode for a few seconds, then one JSON
// line with fps, Mbit/s and latencies.
//
//   screen_host_bench [--synthetic WxH | --portal [--state-dir DIR]] [--seconds N] [--fps N]
//                     [--max WxH] [--codec auto|hevc|h264] [--encoder auto|vaapi|openh264]
//                     [--mbps X] [--animate none|box|full] [--refine-every S]
//                     [--dump FILE] [--out FILE]
//
// --portal needs a saved grant (screen_host_run --grant) and the user's
// graphical session. captureToEncodedMs runs from the picture's arrival to
// the encoded access unit (synthetic: from when the pattern was drawn).
#include <sys/resource.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "screen_host/clock.h"
#include "screen_host/encoder.h"
#include "screen_host/frame_source.h"
#include "screen_host/nal.h"
#include "screen_host/pipeline_linux.h"
#include "screen_host/video_math.h"

namespace {

struct Options {
  int synthW = 1920, synthH = 1080;
  bool portal = false;
  std::string stateDir;
  int seconds = 10;
  int fps = 60;
  int maxW = 0, maxH = 0;
  shs::CodecPreference codec = shs::CodecPreference::kAuto;
  shs::EncoderKind encoder = shs::EncoderKind::kAuto;
  double mbps = 0;
  shs::SyntheticAnimation animate = shs::SyntheticAnimation::kBox;
  double refineEvery = 0;
  std::string dump, out;
};

void Usage(FILE* f) {
  std::fprintf(f,
               "usage: screen_host_bench [--synthetic WxH | --portal [--state-dir DIR]] [--seconds N] [--fps N]\n"
               "                         [--max WxH] [--codec auto|hevc|h264] [--encoder auto|vaapi|openh264]\n"
               "                         [--mbps X] [--animate none|box|full] [--refine-every S]\n"
               "                         [--dump FILE] [--out FILE]\n");
}

bool Parse(int argc, char** argv, Options* o) {
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--synthetic") {
      if (std::sscanf(next().c_str(), "%dx%d", &o->synthW, &o->synthH) != 2) return false;
    } else if (a == "--portal") {
      o->portal = true;
    } else if (a == "--state-dir") {
      o->stateDir = next();
    } else if (a == "--seconds") {
      o->seconds = std::atoi(next().c_str());
    } else if (a == "--fps") {
      o->fps = std::atoi(next().c_str());
    } else if (a == "--max") {
      if (std::sscanf(next().c_str(), "%dx%d", &o->maxW, &o->maxH) != 2) return false;
    } else if (a == "--codec") {
      const std::string c = next();
      o->codec = c == "hevc" ? shs::CodecPreference::kHevc
                 : c == "h264" ? shs::CodecPreference::kH264
                               : shs::CodecPreference::kAuto;
    } else if (a == "--encoder") {
      const std::string e = next();
      o->encoder = e == "vaapi" ? shs::EncoderKind::kVaapi
                   : e == "openh264" ? shs::EncoderKind::kOpenH264
                                     : shs::EncoderKind::kAuto;
    } else if (a == "--mbps") {
      o->mbps = std::atof(next().c_str());
    } else if (a == "--animate") {
      const std::string m = next();
      o->animate = m == "none" ? shs::SyntheticAnimation::kNone
                   : m == "full" ? shs::SyntheticAnimation::kFull
                                 : shs::SyntheticAnimation::kBox;
    } else if (a == "--refine-every") {
      o->refineEvery = std::atof(next().c_str());
    } else if (a == "--dump") {
      o->dump = next();
    } else if (a == "--out") {
      o->out = next();
    } else {
      return false;
    }
  }
  return o->seconds > 0 && o->fps > 0 && o->fps <= 240 && o->synthW >= 16 && o->synthH >= 16;
}

struct Dist {
  std::vector<double> v;
  std::string Json() {
    double sum = 0, mx = 0;
    for (double x : v) {
      sum += x;
      mx = std::max(mx, x);
    }
    const double avg = v.empty() ? 0 : sum / static_cast<double>(v.size());
    const double p50 = shs::Percentile(v, 50), p95 = shs::Percentile(v, 95);
    char buf[160];
    std::snprintf(buf, sizeof buf, "{\"avg\":%.2f,\"p50\":%.2f,\"p95\":%.2f,\"max\":%.2f}", avg, p50, p95, mx);
    return buf;
  }
};

double CpuSeconds() {
  rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
  return static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
         static_cast<double>(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}

int Fail(const Options& o, const std::string& step, const std::string& why) {
  std::string line = "{\"ok\":false,\"step\":\"" + step + "\",\"error\":\"";
  for (char c : why) {
    if (c == '"' || c == '\\') line += '\\';
    if (static_cast<unsigned char>(c) >= 0x20) line += c;
  }
  line += "\"}";
  std::printf("%s\n", line.c_str());
  if (!o.out.empty()) std::ofstream(o.out, std::ios::trunc) << line << "\n";
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--help") == 0) {
      Usage(stdout);
      return 0;
    }
  }
  if (!Parse(argc, argv, &o)) {
    Usage(stderr);
    return 2;
  }
  std::string error;
  std::unique_ptr<shs::FrameSource> source;
  const bool dmabuf = o.encoder != shs::EncoderKind::kOpenH264 && !shs::RenderNodes().empty();
  if (o.portal) {
    if (o.stateDir.empty()) {
      const char* home = std::getenv("HOME");
      o.stateDir = std::string(home ? home : "") + "/.shinphony-agent";
    }
    source = shs::PortalSources(o.stateDir)(dmabuf, &error);
    if (!source) return Fail(o, "portal", error);
  } else {
    source = shs::MakeSyntheticSource(o.synthW, o.synthH, o.fps, o.animate);
  }
  if (!source->Start(&error)) return Fail(o, "capture", error);
  const int srcW = source->width(), srcH = source->height();
  const shs::Size size = shs::FitSize(srcW, srcH, o.maxW, o.maxH);
  // Engine C's starting rule: 0.1 bit per pixel at 30 fps, at most 20 Mbit/s.
  const double bps = o.mbps > 0 ? o.mbps * 1e6 : std::min(20e6, size.width * static_cast<double>(size.height) * 3.0);
  shs::EncoderConfig c;
  c.codec = o.codec;
  c.sourceWidth = srcW;
  c.sourceHeight = srcH;
  c.crop = {0, 0, srcW, srcH};
  c.width = size.width;
  c.height = size.height;
  c.fps = o.fps;
  c.bitsPerSecond = static_cast<uint32_t>(bps);
  std::string log;
  auto enc = shs::MakeEncoder(o.encoder, c, &log);
  if (!enc) return Fail(o, "encoder", log);

  std::ofstream dump;
  if (!o.dump.empty()) dump.open(o.dump, std::ios::binary | std::ios::trunc);
  Dist c2e, encodeMs, refineMs;
  int frames = 0, keyframes = 0, refines = 0, failed = 0;
  uint64_t bytes = 0;
  const double cpu0 = CpuSeconds();
  const int64_t start = shs::NowMicros(), end = start + int64_t{o.seconds} * 1'000'000;
  int64_t firstEncoded = -1, lastEncoded = -1, nextRefine = o.refineEvery > 0 ? start + int64_t(o.refineEvery * 1e6) : -1;
  bool first = true;
  while (shs::NowMicros() < end) {
    if (nextRefine > 0 && shs::NowMicros() >= nextRefine && frames > 0) {
      nextRefine += int64_t(o.refineEvery * 1e6);
      shs::EncodedPicture ep;
      const int64_t t0 = shs::NowMicros();
      if (enc->EncodeRefine(&ep)) {
        refineMs.v.push_back((shs::NowMicros() - t0) / 1000.0);
        ++refines;
        bytes += ep.annexB.size();
        if (dump) dump.write(reinterpret_cast<const char*>(ep.annexB.data()), static_cast<std::streamsize>(ep.annexB.size()));
      }
      continue;
    }
    shs::FrameInfo f;
    if (!source->Next(50, &f) || !f.pictureChanged) continue;
    shs::Picture pic;
    if (!source->Acquire(&pic, !enc->dmabuf())) continue;
    shs::EncodedPicture ep;
    const int64_t t0 = shs::NowMicros();
    const bool ok = enc->Encode(pic, first, &ep);
    source->Release();
    const int64_t t1 = shs::NowMicros();
    if (!ok) {
      ++failed;
      continue;
    }
    first = false;
    ++frames;
    keyframes += ep.keyframe ? 1 : 0;
    bytes += ep.annexB.size();
    encodeMs.v.push_back((t1 - t0) / 1000.0);
    c2e.v.push_back((t1 - f.captureMicros) / 1000.0);
    if (firstEncoded < 0) firstEncoded = t1;
    lastEncoded = t1;
    if (dump) dump.write(reinterpret_cast<const char*>(ep.annexB.data()), static_cast<std::streamsize>(ep.annexB.size()));
  }
  const double cpu = CpuSeconds() - cpu0;
  const double secs = (shs::NowMicros() - start) / 1e6;
  const double span = lastEncoded > firstEncoded ? (lastEncoded - firstEncoded) / 1e6 : 0;
  source->Stop();
  std::string name = enc->name();
  for (char& ch : name) {
    if (ch == '"' || ch == '\\') ch = '_';
  }
  char head[768];
  std::snprintf(head, sizeof head,
                "{\"ok\":true,\"encoder\":\"%s\",\"codec\":\"%s\",\"source\":\"%s\",\"sourceSize\":\"%dx%d\","
                "\"size\":\"%dx%d\",\"targetFps\":%d,\"seconds\":%.2f,\"frames\":%d,\"keyframes\":%d,\"failed\":%d,"
                "\"fps\":%.2f,\"mbps\":%.2f,\"targetMbps\":%.2f,\"cpuPercent\":%.1f,\"refines\":%d,",
                name.c_str(), enc->codec() == shs::Codec::kHevc ? "hevc" : "h264", o.portal ? "portal" : "synthetic",
                srcW, srcH, enc->width(), enc->height(), o.fps, secs, frames, keyframes, failed,
                span > 0 ? (frames - 1) / span : 0, secs > 0 ? bytes * 8 / secs / 1e6 : 0, bps / 1e6,
                secs > 0 ? cpu / secs * 100 : 0, refines);
  std::string line = std::string(head) + "\"captureToEncodedMs\":" + c2e.Json() + ",\"encodeMs\":" + encodeMs.Json() +
                     ",\"refineMs\":" + refineMs.Json() + "}";
  std::printf("%s\n", line.c_str());
  if (!o.out.empty()) std::ofstream(o.out, std::ios::trunc) << line << "\n";
  return 0;
}
