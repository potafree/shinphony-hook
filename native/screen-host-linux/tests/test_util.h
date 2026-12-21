// Helpers for the Linux host's tests: temporary state folders (under
// TMPDIR, removed afterwards), files with a given mode, loopback clients,
// and an H.264 decoder (OpenH264) to look at what the encoders wrote.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace shs_test {

class TempDir {
 public:
  TempDir();
  ~TempDir();
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

bool WriteFile(const std::string& path, const std::string& content, unsigned mode);
std::string ReadFile(const std::string& path);
unsigned FileMode(const std::string& path);  // permission bits, or 0xFFFF when missing
bool Exists(const std::string& path);

using Bytes = std::vector<uint8_t>;
int Connect(int port, int timeoutMs = 3000);
void SendAll(int s, const Bytes& b);
// Messages until the connection closes, count arrived, or the timeout.
std::vector<std::pair<uint8_t, Bytes>> ReadMessages(int s, size_t count);
bool Closed(int s);

struct DecodedPicture {
  int width = 0, height = 0;
  std::vector<uint8_t> y, u, v;  // tightly packed
  uint8_t Y(int x, int yy) const { return y[static_cast<size_t>(yy) * width + x]; }
  uint8_t U(int x, int yy) const { return u[static_cast<size_t>(yy / 2) * (width / 2) + x / 2]; }
  uint8_t V(int x, int yy) const { return v[static_cast<size_t>(yy / 2) * (width / 2) + x / 2]; }
};

// Decodes an H.264 Annex B stream; the last picture, or width 0.
class H264Decoder {
 public:
  H264Decoder();
  ~H264Decoder();
  bool Decode(const Bytes& annexB, DecodedPicture* out);

 private:
  void* dec_ = nullptr;
};

// The SPS NAL unit (no start code) of an Annex B stream; empty when none.
Bytes FindNal(const Bytes& annexB, bool hevc, int type);

}  // namespace shs_test
