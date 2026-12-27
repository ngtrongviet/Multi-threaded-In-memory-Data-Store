# Unit tests: one GoogleTest executable. Every TEST becomes its own CTest test.
add_executable(coreshard_tests
  ascii_test.cpp
  buffer_test.cpp
  clock_test.cpp
  cmd_admin_test.cpp
  cmd_keys_test.cpp
  cmd_strings_test.cpp
  cmd_table_test.cpp
  conn_test.cpp
  dict_test.cpp
  expiry_test.cpp
  fd_test.cpp
  integer_test.cpp
  loadgen_engine_test.cpp
  loadgen_resp_test.cpp
  loadgen_stats_test.cpp
  loop_test.cpp
  mailbox_test.cpp
  options_test.cpp
  reply_slots_test.cpp
  resp_parser_test.cpp
  resp_writer_test.cpp
  router_test.cpp
  sanitizer_canary_test.cpp
  server_test.cpp
  shard_test.cpp
  sn_server_test.cpp
  spsc_queue_test.cpp
  store_test.cpp
  striped_store_test.cpp
  wake_suppression_test.cpp)
target_link_libraries(coreshard_tests PRIVATE coreshard_core coreshard_loadgen GTest::gtest_main)
coreshard_enable_warnings(coreshard_tests)

include(GoogleTest)
# PRE_TEST lists the tests when ctest runs rather than as a build step, so a test binary that
# can't start (a sanitizer refusing to run, say) shows up as a failed test, not a broken build.
# The sanitizer canaries are deliberate bugs: ctest never registers them; they're run by hand.
# NO_PRETTY_VALUES keeps GoogleTest's own names for parameterised cases. Without it, CMake pastes
# each printed parameter into the CTest name, and a struct prints as raw bytes, pointers included,
# so the names changed on every run.
# TIMEOUT: a deadlock (M3's threaded tests) fails its own test after two minutes instead of
# hanging the whole CI job until the job's timeout.
gtest_discover_tests(coreshard_tests
  DISCOVERY_MODE PRE_TEST
  NO_PRETTY_VALUES
  TEST_FILTER "-SanitizerCanary.*"
  PROPERTIES TIMEOUT 120)
