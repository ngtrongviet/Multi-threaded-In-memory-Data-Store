// The load generator's engine (spec M6 task 2): T threads, each with its own epoll instance and C
// connections, sending requests and timing the replies.
//
// Open loop (rate > 0): each connection follows its own Poisson schedule at R / (T * C). A request
// goes out at its intended time, or as soon as possible after it if the connection already has
// `pipeline` requests in flight. Latency is reply time minus *intended* send time, so a request
// that had to wait for a stalled server is charged for the wait: the correction for coordinated
// omission, as in wrk2. Send lag (actual minus intended send time, not counting waits for a full
// pipeline) measures the generator itself: a run whose p99 lag exceeds 1 ms is invalid.
//
// Every request is also timed from its actual send, the clock that memtier uses. That number is
// for the low-load cross-check with memtier only (spec M6 task 4): it leaves out the send lag and
// any wait for a full pipeline, which hides queueing just as a closed loop does.
//
// Closed loop (rate 0): every connection keeps `pipeline` requests in flight, like memtier. For
// cross-checks only: closed-loop latency hides queueing, so it is never reported as latency.
//
// Preload: SET every key once, the key space split into one contiguous slice per connection.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "loadgen/histogram.h"
#include "loadgen/workload.h"

namespace coreshard::loadgen {

enum class Mode : std::uint8_t { Open, Closed, Preload };

struct Config {
  std::string host = "127.0.0.1";
  std::uint16_t port = 7379;
  unsigned threads = 1;
  unsigned connections = 1;  // per thread
  unsigned pipeline = 1;     // most requests in flight on one connection
  Mode mode = Mode::Open;
  double rate = 1000.0;      // open loop: requests per second, over all connections
  double warmup_s = 0.0;     // requests due (open) or sent (closed) in it aren't measured
  double duration_s = 10.0;  // the measured window, after the warm-up
  double drain_s = 5.0;      // after the window: how long in-window requests may still complete
  std::uint64_t seed = 1;
  WorkloadSpec workload;
};

// Validity limits (spec §8 method, step 7, and M6 task 4).
struct Limits {
  double max_send_lag_p99_us = 1000.0;  // the generator kept to its schedule
  double max_thread_cpu = 0.90;         // ... and wasn't itself the bottleneck
};

struct Result {
  Histogram latency;            // ns; measured requests only
  Histogram latency_from_send;  // ns; the same requests, timed from the send: cross-checks only
  Histogram send_lag;           // ns; measured requests only, open loop
  std::uint64_t scheduled = 0;  // measured requests: due in the window (open), sent in it (closed)
  std::uint64_t completed = 0;  // ... whose reply arrived
  std::uint64_t error_replies = 0;      // over the whole run, warm-up included
  std::uint64_t connection_errors = 0;  // failed connects, resets, unexpected replies
  double window_s = 0.0;
  std::vector<double> thread_cpu;     // CPU time / wall time over the window, per thread
  std::vector<std::string> failures;  // why a thread stopped early

  [[nodiscard]] std::uint64_t unfinished() const noexcept { return scheduled - completed; }
  [[nodiscard]] double throughput() const noexcept {
    return window_s > 0.0 ? static_cast<double>(completed) / window_s : 0.0;
  }
};

// Runs the configuration. Throws std::invalid_argument for a configuration that can't run.
[[nodiscard]] Result run(const Config& config);

// Why a run doesn't count (empty: it does): errors, unfinished requests, a send-lag p99 or a
// thread's CPU above the limits. Preload runs are judged on errors and completion only.
[[nodiscard]] std::vector<std::string> invalid_reasons(const Result& result, const Config& config,
                                                       const Limits& limits);

}  // namespace coreshard::loadgen
