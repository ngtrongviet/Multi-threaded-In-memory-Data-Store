# coreshard: top-level build. One static library holds all logic; every executable stays thin.
cmake_minimum_required(VERSION 3.28)

project(coreshard
    VERSION 0.0.1
    DESCRIPTION "Redis-compatible in-memory key-value server, one keyspace shard per core (C++20)"
    LANGUAGES C CXX)

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
    message(FATAL_ERROR "In-source builds are not supported. Use a preset: cmake --preset debug")
endif()

# Language settings for every target in this tree, third-party code included.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)  # fail rather than silently fall back to an older standard
set(CMAKE_CXX_EXTENSIONS OFF)        # -std=c++20, not the GNU dialect -std=gnu++20
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)  # no C++20 modules here: skip the per-file scan step

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(warnings)

# Build metadata, generated into the build tree (never the source tree).
configure_file(src/util/version.h.in "${PROJECT_BINARY_DIR}/generated/util/version.h" @ONLY)

# -----------------------------------------------------------------------------------------------
# coreshard_core: every piece of logic. The server, tests, fuzzers and benchmarks all link it.
add_library(coreshard_core STATIC
    src/server/options.cpp)
target_include_directories(coreshard_core
  PUBLIC  "${PROJECT_SOURCE_DIR}/src"         # consumers write #include "server/options.h"
  PRIVATE "${PROJECT_BINARY_DIR}/generated")  # only the library's own files see generated headers
coreshard_enable_warnings(coreshard_core)

# -----------------------------------------------------------------------------------------------
# coreshard-server: a thin executable around coreshard_core.
add_executable(coreshard-server src/server/main.cpp)
target_link_libraries(coreshard-server PRIVATE coreshard_core)
coreshard_enable_warnings(coreshard-server)