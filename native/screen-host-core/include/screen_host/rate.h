// Engine C pacing (the macOS host's ScreenRateController): at most max fps,
// no new frame while more than the send budget (2 x RTT, 50-250 ms of video at
// the current bitrate) is queued, and a bitrate between the floor and the
// ceiling that backs off while the link is behind and climbs back while it
// keeps up. Not thread-safe.
#pragma once

#include <cstdint>

namespace shs {

class RateController {
 public:
  RateController(int64_t minBps = 2'000'000, int64_t maxBps = 6'000'000, int64_t startBps = 4'000'000,
                 int maxFps = 30, double budgetSeconds = 0.25);
  // The client's limits; 0 keeps the default ceiling / 30 fps.
  void Configure(int64_t maxBitsPerSecond, int maxFps);
  void SetRoundTrip(int millis);
  int64_t bitsPerSecond() const { return bps_; }
  int64_t budgetBytes() const;
  // Whether a frame captured at nowMicros should be encoded and sent.
  bool Admit(int64_t nowMicros, int64_t inFlightBytes);

 private:
  void Adjust(int64_t now, bool behind);
  int64_t bps_, min_, max_, defaultMin_, defaultMax_;
  int64_t frameIntervalMicros_;
  double budgetSeconds_;
  int64_t lastAdmitted_ = -1, lastChange_ = 0, lastBehind_ = -1;
};

}  // namespace shs
