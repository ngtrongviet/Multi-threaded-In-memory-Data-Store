# coreshard-loadgen (spec M6 task 2): the open-loop load generator. Its logic is a library of its
# own, so the unit tests can check the statistics it rests on (Zipf, Poisson, histogram merging).
add_library(coreshard_loadgen STATIC
  engine.cpp
  histogram.cpp
  reply.cpp
  report.cpp
  workload.cpp
  zipf.cpp)
target_include_directories(coreshard_loadgen PUBLIC "${PROJECT_SOURCE_DIR}/tools")
target_link_libraries(coreshard_loadgen
  PUBLIC  coreshard_core                        # util/fd.h, and the version line
          Threads::Threads
  PRIVATE hdr_histogram::hdr_histogram_static)  # only histogram.cpp includes it
coreshard_enable_warnings(coreshard_loadgen)

add_executable(coreshard-loadgen main.cpp)
target_link_libraries(coreshard-loadgen PRIVATE coreshard_loadgen CLI11::CLI11)
coreshard_enable_warnings(coreshard-loadgen)
