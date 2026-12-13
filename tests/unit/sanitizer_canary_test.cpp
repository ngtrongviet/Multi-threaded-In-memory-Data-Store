// Positive controls for the sanitizer presets. Each canary commits one bug that one sanitizer
// must report. A sanitizer build that silently lost its instrumentation looks exactly like a
// clean one, so these prove the presets really work.
//
// They never run by accident: ctest doesn't register them (see TEST_FILTER in CMakeLists.txt),
// and run directly they skip themselves unless CORESHARD_CANARY names them, e.g.
//   CORESHARD_CANARY=heap build/asan/tests/unit/coreshard_tests --gtest_filter='SanitizerCanary.*'
// A canary that passes means its sanitizer is NOT working.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdlib>
#include <limits>
#include <string_view>
#include <thread>
#include <vector>

namespace {

bool Armed(std::string_view name) {
  const char* armed = std::getenv("CORESHARD_CANARY");
  return armed != nullptr && name == armed;
}

TEST(SanitizerCanary, HeapBufferOverflow) {  // asan preset: AddressSanitizer
  if (!Armed("heap")) GTEST_SKIP() << "set CORESHARD_CANARY=heap to arm";
  std::vector<int> v(4);
  volatile std::size_t i = v.size();  // volatile: keep the compiler from proving the bug
  EXPECT_EQ(v[i], 0);                 // one past the end
}

TEST(SanitizerCanary, SignedIntegerOverflow) {  // asan preset: UndefinedBehaviorSanitizer
  if (!Armed("ub")) GTEST_SKIP() << "set CORESHARD_CANARY=ub to arm";
  volatile int x = std::numeric_limits<int>::max();
  EXPECT_LT(x, x + 1);  // undefined behaviour
}

TEST(SanitizerCanary, DataRace) {  // tsan preset: ThreadSanitizer
  if (!Armed("race")) GTEST_SKIP() << "set CORESHARD_CANARY=race to arm";
  int counter = 0;  // deliberately not atomic
  {
    std::jthread a([&counter] {
      for (int i = 0; i < 100000; ++i) ++counter;
    });
    std::jthread b([&counter] {
      for (int i = 0; i < 100000; ++i) ++counter;
    });
  }
  EXPECT_GT(counter, 0);
}

}  // namespace
