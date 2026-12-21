#include "check.h"
#include "screen_host/rate.h"

namespace {

TEST(RateCapsAt30Fps) {
  shs::RateController rate;
  int admitted = 0;
  for (int i = 0; i < 120; ++i) admitted += rate.Admit(int64_t{i} * 16'667, 0) ? 1 : 0;
  CHECK(admitted >= 58 && admitted <= 62);  // 2 s of 60 fps capture
}

TEST(RateDropsFramesAndBacksOffWhileBehind) {
  shs::RateController rate;
  CHECK(rate.bitsPerSecond() == 4'000'000);
  const int64_t backlog = rate.bitsPerSecond() / 8;
  int admitted = 0;
  for (int i = 0; i < 60; ++i) admitted += rate.Admit(int64_t{i} * 33'334, backlog) ? 1 : 0;
  CHECK(admitted == 0);
  CHECK(rate.bitsPerSecond() == 2'000'000);
}

TEST(RateClimbsBackOnAClearLink) {
  shs::RateController rate;
  for (int i = 0; i < 30; ++i) rate.Admit(int64_t{i} * 33'334, 1'000'000);
  CHECK(rate.bitsPerSecond() == 2'000'000);
  for (int i = 30; i < 600; ++i) rate.Admit(int64_t{i} * 33'334, 0);
  CHECK(rate.bitsPerSecond() == 6'000'000);
}

TEST(RateConfigureAndRoundTrip) {
  shs::RateController rate;
  rate.Configure(1'000'000, 60);
  CHECK(rate.bitsPerSecond() == 1'000'000);
  int admitted = 0;
  for (int i = 0; i < 120; ++i) admitted += rate.Admit(int64_t{i} * 16'667, 0) ? 1 : 0;
  CHECK(admitted >= 115);  // 60 fps allowed
  rate.Configure(0, 0);    // host defaults: 6 Mbit/s ceiling, 30 fps; floor min(2M, 6M / 4)
  CHECK(rate.bitsPerSecond() == 1'500'000);
  rate.Configure(100'000, 0);  // floor of the ceiling is 250 kbit/s
  CHECK(rate.bitsPerSecond() == 250'000);
  shs::RateController r2;
  r2.SetRoundTrip(10);  // backlog 2 x RTT, at least 50 ms
  CHECK(r2.budgetBytes() == 4'000'000 / 8 * 50 / 1000);
  r2.SetRoundTrip(500);  // at most 250 ms
  CHECK(r2.budgetBytes() == 4'000'000 / 8 * 250 / 1000);
  r2.SetRoundTrip(60);
  CHECK(r2.budgetBytes() == 4'000'000 / 8 * 120 / 1000);
}

}  // namespace
