# Third-party dependencies, each pinned to the commit that its release tag points at.
#
# Why a commit hash and not the tag name: a hash names exactly one source tree, so this repo's
# history stays traceable to the exact dependency code, a moved tag can't change the build, and
# CMake skips the network on re-configure once the commit is present. The tag is kept as a comment.
#
# Upgrading one: look up the new tag's commit (use the "^{}" line when there is one),
#   git ls-remote --tags https://github.com/<owner>/<repo> 'refs/tags/<tag>' 'refs/tags/<tag>^{}'
# replace GIT_TAG and its comment, re-run every preset, and refresh results/ENVIRONMENT.md.
include(FetchContent)

# Switch off the parts of each dependency we never use: their own tests, install rules, extra
# programs. These must be set before FetchContent_MakeAvailable().
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)  # let option() in older CMake projects honour these
set(INSTALL_GTEST OFF)
set(BENCHMARK_ENABLE_TESTING OFF)
set(BENCHMARK_ENABLE_INSTALL OFF)
set(BENCHMARK_INSTALL_DOCS OFF)
set(BENCHMARK_ENABLE_WERROR OFF)  # third-party warnings must never fail our build
set(HDR_HISTOGRAM_BUILD_PROGRAMS OFF)
set(HDR_HISTOGRAM_BUILD_SHARED OFF)
set(HDR_HISTOGRAM_INSTALL_SHARED OFF)
set(HDR_HISTOGRAM_INSTALL_STATIC OFF)

# SYSTEM: their headers are system headers to us, so our -Werror never fires inside them.
# EXCLUDE_FROM_ALL: a dependency builds only when one of our targets links it.
FetchContent_Declare(googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG        063de7e9578f82b369302001269680b4b1553359  # v1.18.0
  SYSTEM EXCLUDE_FROM_ALL)
FetchContent_Declare(benchmark
  GIT_REPOSITORY https://github.com/google/benchmark.git
  GIT_TAG        a6b4a9f00b36c19af9997d68a1cf6e0b5b3d032c  # v1.10.0
  SYSTEM EXCLUDE_FROM_ALL)
FetchContent_Declare(xxhash
  GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git
  GIT_TAG        c87183a77d67f7d37e3d2d1b7eaac5e7c695e4f0  # v0.8.4
  SYSTEM EXCLUDE_FROM_ALL)
FetchContent_Declare(hdr_histogram
  GIT_REPOSITORY https://github.com/HdrHistogram/HdrHistogram_c.git
  GIT_TAG        30e9ce6ef5dcdc60f9270e1ca03c0966eaaf71d0  # 0.12.1
  SYSTEM EXCLUDE_FROM_ALL)
FetchContent_Declare(cli11
  GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
  GIT_TAG        cbd58a3696887b34c70949aef21a71735a0c2ad5  # v2.7.2
  SYSTEM EXCLUDE_FROM_ALL)

FetchContent_MakeAvailable(googletest benchmark xxhash hdr_histogram cli11)

# xxHash has no top-level CMakeLists.txt, so the line above only downloads it. coreshard uses its
# single header (with XXH_INLINE_ALL), so expose exactly that directory as an interface target.
add_library(xxhash_header INTERFACE)
target_include_directories(xxhash_header SYSTEM INTERFACE "${xxhash_SOURCE_DIR}")
add_library(xxHash::header ALIAS xxhash_header)

# abseil, for dict_bench's absl::flat_hash_map only (spec §4: "abseil for benchmark comparison
# only"). Fetched when the benchmarks are built, so no other preset downloads or builds it.
if(CORESHARD_BUILD_BENCH AND CORESHARD_BENCH_ABSL)
  set(ABSL_PROPAGATE_CXX_STD ON)  # abseil's targets require C++17; ours are C++20 anyway
  set(ABSL_BUILD_TESTING OFF)
  set(ABSL_ENABLE_INSTALL OFF)
  FetchContent_Declare(abseil
    GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
    GIT_TAG        2065f4ded0558c6f89fee67c8e5228feb4eb960e  # 20260817.0 (LTS)
    SYSTEM EXCLUDE_FROM_ALL)
  FetchContent_MakeAvailable(abseil)
endif()

# Targets to link against: GTest::gtest_main, benchmark::benchmark, xxHash::header,
# hdr_histogram::hdr_histogram_static, CLI11::CLI11, and for dict_bench absl::flat_hash_map
