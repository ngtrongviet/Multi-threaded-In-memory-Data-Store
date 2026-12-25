// What a run leaves behind (spec M6 task 2): a JSON summary that bench/run_matrix.py reads, and
// the latency histogram's percentile distribution in HdrHistogram's .hgrm format.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "loadgen/engine.h"

namespace coreshard::loadgen {

struct Report {
  std::string_view version;
  const Config* config = nullptr;
  const Limits* limits = nullptr;
  const Result* result = nullptr;
  std::vector<std::string> invalid;  // invalid_reasons(): empty when the run counts
};

// The summary as one JSON object. Latencies are in microseconds.
[[nodiscard]] std::string to_json(const Report& report);

// One line for the terminal: throughput, latency percentiles, send lag, CPU, valid or why not.
[[nodiscard]] std::string to_line(const Report& report);

}  // namespace coreshard::loadgen
