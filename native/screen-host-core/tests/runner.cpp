#include <cstdio>

#include "check.h"

int main() {
  for (auto& [name, fn] : shs_test::Registry::tests()) {
    const int before = shs_test::Registry::failures();
    fn();
    if (shs_test::Registry::failures() != before) std::fprintf(stderr, "FAIL %s\n", name);
  }
  const int failures = shs_test::Registry::failures();
  if (failures) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("%zu tests passed\n", shs_test::Registry::tests().size());
  return 0;
}
