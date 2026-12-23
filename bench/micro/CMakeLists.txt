# Micro-benchmarks (spec M5 task 8). Only the release preset builds them (CORESHARD_BUILD_BENCH):
# numbers from a debug or sanitizer build would mean nothing.
add_executable(dict_bench dict_bench.cpp)
target_link_libraries(dict_bench PRIVATE
  coreshard_core
  benchmark::benchmark
  hdr_histogram::hdr_histogram_static)
if(CORESHARD_BENCH_ABSL)
  target_link_libraries(dict_bench PRIVATE absl::flat_hash_map)
  target_compile_definitions(dict_bench PRIVATE CORESHARD_BENCH_ABSL=1)
else()
  target_compile_definitions(dict_bench PRIVATE CORESHARD_BENCH_ABSL=0)
endif()
coreshard_enable_warnings(dict_bench)
