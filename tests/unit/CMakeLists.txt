# Unit tests: one GoogleTest executable. Every TEST becomes its own CTest test.
add_executable(coreshard_tests
  buffer_test.cpp
  options_test.cpp
  resp_writer_test.cpp
  sanitizer_canary_test.cpp)
target_link_libraries(coreshard_tests PRIVATE coreshard_core GTest::gtest_main)
coreshard_enable_warnings(coreshard_tests)

include(GoogleTest)
# PRE_TEST lists the tests when ctest runs rather than as a build step, so a test binary that
# can't start (a sanitizer refusing to run, say) shows up as a failed test, not a broken build.
# The sanitizer canaries are deliberate bugs: ctest never registers them; they're run by hand.
gtest_discover_tests(coreshard_tests
  DISCOVERY_MODE PRE_TEST
  TEST_FILTER "-SanitizerCanary.*")