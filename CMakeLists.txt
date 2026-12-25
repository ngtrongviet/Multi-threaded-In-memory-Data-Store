# coreshard: top-level build. One static library holds all logic; every executable stays thin.
cmake_minimum_required(VERSION 3.28)

project(coreshard
  VERSION 0.0.1
  DESCRIPTION "Redis-compatible in-memory key-value server, one keyspace shard per core (C++20)"
  LANGUAGES C CXX)  # C: HdrHistogram_c and xxHash are C libraries

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not supported. Use a preset: cmake --preset debug")
endif()

# Language settings for every target in this tree, third-party code included.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)  # fail rather than silently fall back to an older standard
set(CMAKE_CXX_EXTENSIONS OFF)        # -std=c++20, not the GNU dialect -std=gnu++20
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)  # no C++20 modules here: skip the per-file scan step

# Micro-benchmarks (spec M5 task 8, bench/micro), built by the release preset only. dict_bench
# compares against absl::flat_hash_map, which needs abseil: the one dependency fetched for a
# benchmark alone (spec §4), so turning CORESHARD_BENCH_ABSL off builds the rest without it.
option(CORESHARD_BUILD_BENCH "Build the micro-benchmarks in bench/micro" OFF)
option(CORESHARD_BENCH_ABSL "dict_bench also measures absl::flat_hash_map (fetches abseil)" ON)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(warnings)
include(sanitizers)  # before deps, so third-party code is instrumented too
include(deps)

# The server runs one thread per event loop (spec M3). -pthread rather than a bare -lpthread: it
# also sets the compiler's thread-safety defines on toolchains that still need them.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# M2's positive control for the differential test: ON plants a deliberate bug (INCR adds 2) that
# the difftest must catch. Only in a build directory of its own (build/planted): every preset
# forces it OFF, and the server's --version line names the bug whenever it is ON.
option(CORESHARD_PLANTED_BUG "Plant a bug (INCR adds 2) for the difftest's positive control" OFF)
if(CORESHARD_PLANTED_BUG)
  message(WARNING "CORESHARD_PLANTED_BUG is ON: this build's INCR adds 2")
  set(CORESHARD_PLANTED_BUG_CXX true)
else()
  set(CORESHARD_PLANTED_BUG_CXX false)
endif()

# Build metadata, generated into the build tree (never the source tree).
configure_file(src/util/version.h.in "${PROJECT_BINARY_DIR}/generated/util/version.h" @ONLY)

# -----------------------------------------------------------------------------------------------
# coreshard_core: every piece of logic. The server, tests, fuzzers and benchmarks all link it.
add_library(coreshard_core STATIC
  src/cmd/admin.cpp
  src/cmd/keys.cpp
  src/cmd/router.cpp
  src/cmd/strings.cpp
  src/cmd/table.cpp
  src/msg/mailbox.cpp
  src/msg/outbox.cpp
  src/resp/parser.cpp
  src/resp/writer.cpp
  src/server/conn.cpp
  src/server/loop.cpp
  src/server/options.cpp
  src/server/server.cpp
  src/server/shard.cpp
  src/store/dict.cpp
  src/store/expiry.cpp
  src/store/store.cpp
  src/store/striped_store.cpp)
target_include_directories(coreshard_core
  PUBLIC  "${PROJECT_SOURCE_DIR}/src"         # consumers write #include "server/options.h"
  PRIVATE "${PROJECT_BINARY_DIR}/generated")  # only the library's own files see generated headers
target_link_libraries(coreshard_core
  PUBLIC  xxHash::header   # util/hash.h, which public headers include, needs xxhash.h
          Threads::Threads # the server runs one std::jthread per event loop
  PRIVATE CLI11::CLI11)    # an implementation detail: no public header mentions CLI11
coreshard_enable_warnings(coreshard_core)

# -----------------------------------------------------------------------------------------------
# coreshard-server: a thin executable around coreshard_core.
add_executable(coreshard-server src/server/main.cpp)
target_link_libraries(coreshard-server PRIVATE coreshard_core)
coreshard_enable_warnings(coreshard-server)

# -----------------------------------------------------------------------------------------------
# coreshard-loadgen: the open-loop load generator (spec M6), with its own library for the tests.
add_subdirectory(tools/loadgen)

# -----------------------------------------------------------------------------------------------
# Tests: everything registered below runs with `ctest --preset <name>`.
enable_testing()
add_subdirectory(tests/unit)

# -----------------------------------------------------------------------------------------------
# Fuzz targets need libFuzzer, so only the fuzz preset (Clang) builds them.
if(CORESHARD_SANITIZER STREQUAL "fuzz")
  add_subdirectory(fuzz)
endif()

# -----------------------------------------------------------------------------------------------
# Benchmarks (see the options above).
if(CORESHARD_BUILD_BENCH)
  add_subdirectory(bench/micro)
endif()
