#include "test_util.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ftw.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wels/codec_api.h>

#include <cstdlib>
#include <map>
#include <mutex>
#include <cstring>

#include "screen_host/nal.h"

namespace shs_test {

TempDir::TempDir() {
  const char* base = std::getenv("TMPDIR");
  std::string tmpl = std::string(base && *base ? base : "/tmp") + "/shs-linux-test-XXXXXX";
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  if (mkdtemp(buf.data())) path_ = buf.data();
}

TempDir::~TempDir() {
  if (path_.empty()) return;
  nftw(
      path_.c_str(),
      [](const char* p, const struct stat*, int, struct FTW*) { return remove(p); }, 16, FTW_DEPTH | FTW_PHYS);
}

bool WriteFile(const std::string& path, const std::string& content, unsigned mode) {
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0) return false;
  const bool ok = write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size());
  fchmod(fd, mode);
  close(fd);
  return ok;
}

std::string ReadFile(const std::string& path) {
  std::string out;
  const int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) return out;
  char buf[4096];
  for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;) out.append(buf, static_cast<size_t>(n));
  close(fd);
  return out;
}

unsigned FileMode(const std::string& path) {
  struct stat st{};
  if (lstat(path.c_str(), &st) != 0) return 0xFFFF;
  return st.st_mode & 07777;
}

bool Exists(const std::string& path) {
  struct stat st{};
  return lstat(path.c_str(), &st) == 0;
}

namespace {
std::mutex& LeftoverMu() {
  static std::mutex mu;
  return mu;
}
std::map<int, Bytes>& Leftover() {
  static std::map<int, Bytes> m;
  return m;
}
}  // namespace

int Connect(int port, int timeoutMs) {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  {
    std::lock_guard<std::mutex> lock(LeftoverMu());
    Leftover().erase(s);
  }
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(port));
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    close(s);
    return -1;
  }
  timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  return s;
}

void SendAll(int s, const Bytes& b) { (void)!send(s, b.data(), b.size(), MSG_NOSIGNAL); }

std::vector<std::pair<uint8_t, Bytes>> ReadMessages(int s, size_t count) {
  // What one recv brought beyond `count` messages waits for the next call
  // on the same socket (Connect forgets it for a reused descriptor).
  auto& mu = LeftoverMu();
  auto& leftover = Leftover();
  Bytes buf;
  {
    std::lock_guard<std::mutex> lock(mu);
    buf = std::move(leftover[s]);
    leftover.erase(s);
  }
  std::vector<std::pair<uint8_t, Bytes>> out;
  uint8_t tmp[65536];
  for (;;) {
    while (out.size() < count && buf.size() >= 5) {
      const size_t len = (size_t{buf[1]} << 24) | (size_t{buf[2]} << 16) | (size_t{buf[3]} << 8) | buf[4];
      if (buf.size() < 5 + len) break;
      out.emplace_back(buf[0], Bytes(buf.begin() + 5, buf.begin() + 5 + static_cast<std::ptrdiff_t>(len)));
      buf.erase(buf.begin(), buf.begin() + 5 + static_cast<std::ptrdiff_t>(len));
    }
    if (out.size() >= count) break;
    const ssize_t n = recv(s, tmp, sizeof tmp, 0);
    if (n <= 0) break;
    buf.insert(buf.end(), tmp, tmp + n);
  }
  if (!buf.empty()) {
    std::lock_guard<std::mutex> lock(mu);
    leftover[s] = std::move(buf);
  }
  return out;
}

bool Closed(int s) {
  char c;
  return recv(s, &c, 1, 0) <= 0;
}

H264Decoder::H264Decoder() {
  ISVCDecoder* d = nullptr;
  if (WelsCreateDecoder(&d) != 0 || !d) return;
  int quiet = WELS_LOG_QUIET;
  d->SetOption(DECODER_OPTION_TRACE_LEVEL, &quiet);
  SDecodingParam p{};
  p.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
  p.eEcActiveIdc = ERROR_CON_DISABLE;
  if (d->Initialize(&p) != 0) {
    WelsDestroyDecoder(d);
    return;
  }
  dec_ = d;
}

H264Decoder::~H264Decoder() {
  if (!dec_) return;
  auto* d = static_cast<ISVCDecoder*>(dec_);
  d->Uninitialize();
  WelsDestroyDecoder(d);
}

bool H264Decoder::Decode(const Bytes& annexB, DecodedPicture* out) {
  if (!dec_) return false;
  auto* d = static_cast<ISVCDecoder*>(dec_);
  uint8_t* planes[3] = {};
  SBufferInfo info{};
  if (d->DecodeFrameNoDelay(annexB.data(), static_cast<int>(annexB.size()), planes, &info) != 0) return false;
  // OpenH264's decoder holds Main and High profile pictures for reordering
  // even when the stream has none: flush to get the picture.
  if (info.iBufferStatus != 1 && d->FlushFrame(planes, &info) != 0) return false;
  if (info.iBufferStatus != 1) return false;
  const int w = info.UsrData.sSystemBuffer.iWidth, h = info.UsrData.sSystemBuffer.iHeight;
  const int ys = info.UsrData.sSystemBuffer.iStride[0], cs = info.UsrData.sSystemBuffer.iStride[1];
  out->width = w;
  out->height = h;
  out->y.resize(static_cast<size_t>(w) * h);
  out->u.resize(static_cast<size_t>(w / 2) * (h / 2));
  out->v.resize(out->u.size());
  for (int r = 0; r < h; ++r) std::memcpy(&out->y[static_cast<size_t>(r) * w], planes[0] + static_cast<size_t>(r) * ys, w);
  for (int r = 0; r < h / 2; ++r) {
    std::memcpy(&out->u[static_cast<size_t>(r) * (w / 2)], planes[1] + static_cast<size_t>(r) * cs, w / 2);
    std::memcpy(&out->v[static_cast<size_t>(r) * (w / 2)], planes[2] + static_cast<size_t>(r) * cs, w / 2);
  }
  return true;
}

Bytes FindNal(const Bytes& annexB, bool hevc, int type) {
  for (const shs::NalView& n : shs::SplitAnnexB(annexB.data(), annexB.size())) {
    if (n.size < 2) continue;
    const int t = hevc ? (n.data[0] >> 1) & 0x3F : n.data[0] & 0x1F;
    if (t == type) return Bytes(n.data, n.data + n.size);
  }
  return {};
}

}  // namespace shs_test
