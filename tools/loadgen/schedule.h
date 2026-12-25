// One connection's open-loop send times (spec M6 task 2): a Poisson process at that connection's
// share of the offered rate, R / (T * C). Its gaps are independent and exponentially distributed,
// and they are fixed by the seed alone, never by when replies come back. That independence is what
// makes the load open-loop: a slow reply delays nothing that was already due.
#pragma once

#include <cstdint>
#include <limits>
#include <stdexcept>

#include "loadgen/rng.h"

namespace coreshard::loadgen {

class PoissonSchedule {
 public:
  // No events: next_ns() stays infinite. A closed-loop or preload connection's schedule.
  PoissonSchedule() = default;

  // `rate` events per second, drawn from `rng`; times count nanoseconds from the run's start, the
  // first event one gap after it.
  PoissonSchedule(double rate, Rng rng) : rng_(rng), mean_gap_ns_(rate > 0.0 ? 1e9 / rate : 0.0) {
    if (!(rate > 0.0)) {
      throw std::invalid_argument("PoissonSchedule: the rate must be positive");
    }
    next_ns_ = rng_.exponential(mean_gap_ns_);
  }

  // The current event's time, in nanoseconds since the run's start.
  [[nodiscard]] double next_ns() const noexcept { return next_ns_; }
  [[nodiscard]] double mean_gap_ns() const noexcept { return mean_gap_ns_; }

  // Moves to the following event. Times are kept as doubles: 53 bits hold nanoseconds for over a
  // hundred days without rounding, so gaps are never truncated to whole nanoseconds and summed.
  void advance() noexcept { next_ns_ += rng_.exponential(mean_gap_ns_); }

 private:
  Rng rng_{0};
  double mean_gap_ns_ = 0.0;
  double next_ns_ = std::numeric_limits<double>::infinity();
};

}  // namespace coreshard::loadgen
