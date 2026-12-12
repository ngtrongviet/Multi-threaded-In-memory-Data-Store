# libFuzzer targets (spec M1 and §7). Only the fuzz preset adds this directory: it compiles every
# target with coverage instrumentation, and -fsanitize=fuzzer here links libFuzzer, which
# supplies main(). The 10-minute run each milestone writes new inputs to a scratch directory,
# then merges back only those that add coverage:
#   ./build/fuzz/fuzz/resp_parser_fuzz /tmp/fuzz-new fuzz/corpus -max_total_time=600 -timeout=10
#   ./build/fuzz/fuzz/resp_parser_fuzz -merge=1 fuzz/corpus /tmp/fuzz-new
add_executable(resp_parser_fuzz resp_parser_fuzz.cpp)
target_link_libraries(resp_parser_fuzz PRIVATE coreshard_core)
target_link_options(resp_parser_fuzz PRIVATE -fsanitize=fuzzer)
coreshard_enable_warnings(resp_parser_fuzz)
