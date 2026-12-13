# Sanitizer and fuzzing builds. A preset sets CORESHARD_SANITIZER; this file turns it into
# compile and link flags for EVERY target defined after it, third-party code included. That is
# deliberate: TSan must see all synchronisation, and ASan/UBSan should check dependency code our
# tests drive. Include this file before cmake/deps.cmake.
set(CORESHARD_SANITIZER "" CACHE STRING "Sanitizer build: empty (none), asan, tsan or fuzz")
set_property(CACHE CORESHARD_SANITIZER PROPERTY STRINGS "" asan tsan fuzz)

if(CORESHARD_SANITIZER STREQUAL "")
  return()  # a normal build: nothing to add
endif()

if(CORESHARD_SANITIZER STREQUAL "asan")
  set(_coreshard_sanitize -fsanitize=address,undefined -fno-sanitize-recover=all)
elseif(CORESHARD_SANITIZER STREQUAL "tsan")
  set(_coreshard_sanitize -fsanitize=thread)
elseif(CORESHARD_SANITIZER STREQUAL "fuzz")
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "CORESHARD_SANITIZER=fuzz needs Clang: libFuzzer is part of LLVM")
  endif()
  # Coverage instrumentation + ASan everywhere, but no libFuzzer main(): only the fuzz targets
  # (M1) link with -fsanitize=fuzzer, which supplies main().
  set(_coreshard_sanitize -fsanitize=fuzzer-no-link,address)
else()
  message(FATAL_ERROR "Unknown CORESHARD_SANITIZER '${CORESHARD_SANITIZER}' (use asan, tsan or fuzz)")
endif()

# -O1: sanitized code at -O0 is needlessly slow. -g and frame pointers: readable stack traces.
add_compile_options(-O1 -g -fno-omit-frame-pointer ${_coreshard_sanitize})
add_link_options(${_coreshard_sanitize})
