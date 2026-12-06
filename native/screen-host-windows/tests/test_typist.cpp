#include <cstdint>
#include <string>
#include <vector>

#include "check.h"
#include "late_reader.h"
#include "screen_host/typist.h"

namespace {

using shs::Typist;
using shs_test::LateReader;

std::vector<std::pair<char16_t, bool>> Units(const LateReader& app) {
  std::vector<std::pair<char16_t, bool>> out;
  for (const auto& e : app.injected) out.emplace_back(e.isReturn ? u'\n' : e.unit, e.down);
  return out;
}

TEST(TypistSendsEachKeyEventOnceTheAppReadTheOneBefore) {
  LateReader app;
  int64_t clock = 0;
  Typist t(app.Ports(&clock));
  t.Type("ab");
  CHECK((Units(app) == std::vector<std::pair<char16_t, bool>>{{u'a', true}}));
  CHECK(!t.Done());
  CHECK(app.injected.size() == 1);  // not read yet: nothing more
  app.Read();
  CHECK(!t.Done());  // a up sent, waits for it to be read
  CHECK((Units(app) == std::vector<std::pair<char16_t, bool>>{{u'a', true}, {u'a', false}}));
  app.Read();
  CHECK(!t.Done());  // b down
  app.Read();
  CHECK(!t.Done());  // b up
  app.Read();
  CHECK(t.Done());
  CHECK((Units(app) ==
         std::vector<std::pair<char16_t, bool>>{{u'a', true}, {u'a', false}, {u'b', true}, {u'b', false}}));
  CHECK(app.typed == u"ab");
  CHECK(t.timeouts() == 0);
}

TEST(TypistTypesASurrogatePairOneUnitAtATime) {
  LateReader app;
  int64_t clock = 0;
  Typist t(app.Ports(&clock));
  t.Type("\xF0\x9F\x91\x8B");  // U+1F44B
  for (int i = 0; i < 8 && !t.Done(); ++i) app.Read();
  CHECK(t.Done());
  CHECK((Units(app) == std::vector<std::pair<char16_t, bool>>{
                           {0xD83D, true}, {0xD83D, false}, {0xDC4B, true}, {0xDC4B, false}}));
  CHECK(app.typed == u"\U0001F44B");
}

TEST(TypistTypesLineBreaksAsReturn) {
  LateReader app;
  int64_t clock = 0;
  Typist t(app.Ports(&clock));
  t.Type("a\r\nb");
  for (int i = 0; i < 8 && !t.Done(); ++i) app.Read();
  CHECK(t.Done());
  CHECK(app.typed == u"a\nb");
}

TEST(TypistKeepsALateReaderInStep) {
  // The field case: the app reads only now and then.
  LateReader app;
  int64_t clock = 0;
  Typist t(app.Ports(&clock));
  t.Type(" tierb ok");
  for (int i = 0; i < 100 && !t.Done(); ++i) {
    clock += 40'000;
    app.Read();
  }
  CHECK(t.Done());
  CHECK(app.typed == u" tierb ok");
}

TEST(TypistWithoutAProbeTypesAtOnce) {
  LateReader app;
  int64_t clock = 0;
  Typist t(app.Ports(&clock, /*probe=*/false));
  t.Type("ab");
  CHECK(t.Done());
  CHECK(app.injected.size() == 4);
}

TEST(TypistGivesUpOnAKeyThatIsNotReadAndStopsWaitingAfterThree) {
  LateReader app;
  int64_t clock = 0;
  Typist t(app.Ports(&clock));
  t.Type("abcde");  // the app never reads
  CHECK(!t.Done());
  CHECK(app.injected.size() == 1);
  clock += Typist::kReadTimeoutMicros - 1;
  CHECK(!t.Done());
  clock += 1;
  CHECK(!t.Done());  // a up sent anyway; b down waits
  CHECK(app.injected.size() == 3);
  CHECK(t.timeouts() == 1);
  clock += Typist::kReadTimeoutMicros;
  CHECK(!t.Done());
  CHECK(t.timeouts() == 2);
  clock += Typist::kReadTimeoutMicros;
  CHECK(t.Done());  // third timeout: the rest goes without waiting
  CHECK(t.timeouts() == 3);
  CHECK(app.injected.size() == 10);
  // Every down has its up.
  for (size_t i = 0; i + 1 < app.injected.size(); i += 2) {
    CHECK(app.injected[i].down && !app.injected[i + 1].down && app.injected[i].unit == app.injected[i + 1].unit);
  }
}

TEST(TypistStopsWaitingForTheRestOfTheSession) {
  LateReader app;
  int64_t clock = 0;
  Typist t(app.Ports(&clock));
  t.Type("abc");
  for (int i = 0; i < 3; ++i) {
    clock += Typist::kReadTimeoutMicros;
    t.Done();
  }
  CHECK(t.Done());
  CHECK(t.timeouts() == 3);
  app.Read();
  t.Type("d");  // not waiting: d down and up at once
  CHECK(app.injected.size() == 8);
  CHECK(t.Done());
  app.Read();
  // A new session's typist waits again.
  Typist fresh(app.Ports(&clock));
  fresh.Type("e");
  CHECK(!fresh.Done());
}

TEST(TypistReleaseSendsTheOwedUpAndDropsTheRest) {
  LateReader app;
  int64_t clock = 0;
  Typist t(app.Ports(&clock));
  t.Type("ab");
  t.Release();
  CHECK((Units(app) == std::vector<std::pair<char16_t, bool>>{{u'a', true}, {u'a', false}}));
  CHECK(t.Done());
  app.Read();
  t.Release();  // nothing owed
  CHECK(app.injected.size() == 2);
}

}  // namespace
