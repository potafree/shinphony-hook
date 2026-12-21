// A minimal test harness: TEST(name) registers a function, CHECK records a
// failure with its location, and the runner exits non-zero when any failed.
#pragma once

#include <cstdio>
#include <functional>
#include <vector>

namespace shs_test {

struct Registry {
  static std::vector<std::pair<const char*, std::function<void()>>>& tests() {
    static std::vector<std::pair<const char*, std::function<void()>>> t;
    return t;
  }
  static int& failures() {
    static int f = 0;
    return f;
  }
};

struct Register {
  Register(const char* name, std::function<void()> fn) { Registry::tests().emplace_back(name, std::move(fn)); }
};

}  // namespace shs_test

#define TEST(name)                                                       \
  static void name();                                                    \
  static ::shs_test::Register name##_registered(#name, name);            \
  static void name()

#define CHECK(expr)                                                          \
  do {                                                                       \
    if (!(expr)) {                                                           \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #expr);                                                   \
      ++::shs_test::Registry::failures();                                    \
    }                                                                        \
  } while (0)
