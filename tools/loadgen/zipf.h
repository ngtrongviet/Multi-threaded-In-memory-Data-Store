// Skewed keys (spec M6 task 3): Zipf(theta) ranks from YCSB's ZipfianGenerator, which is Gray et
// al.'s method ("Quickly Generating Billion-Record Synthetic Databases", SIGMOD 1994).
//
// Rank r (0-based) should come up with probability (1 / (r + 1)^theta) / zeta(n, theta), where
// zeta(n, theta) is the sum of 1 / i^theta for i = 1..n. The method gives ranks 0 and 1 exactly
// that probability; above them it inverts a continuous approximation of the distribution, which
// is what makes a draw O(1) after an O(n) setup. The approximation over-weights the next few
// ranks (rank 2 by about 18% at theta 0.9 to 0.99) and spreads the difference over the tail.
// That is the distribution YCSB-style results are quoted with, so it is the one used here.
#pragma once

#include <cstdint>

#include "loadgen/rng.h"

namespace coreshard::loadgen {

class Zipfian {
 public:
  // items >= 2 and 0 < theta < 1: the method divides by 1 - theta. (The spec's theta = 1.2 point
  // was cut, README "Future work".) Sums `items` terms, so build one and share it.
  Zipfian(std::uint64_t items, double theta);

  // A rank in [0, items), 0 the most frequent. Thread-safe: only the caller's Rng changes.
  [[nodiscard]] std::uint64_t next(Rng& rng) const noexcept;

  [[nodiscard]] std::uint64_t items() const noexcept { return items_; }
  [[nodiscard]] double theta() const noexcept { return theta_; }
  [[nodiscard]] double zetan() const noexcept { return zetan_; }

  // Zipf(theta)'s exact probability of a rank (what next() matches for ranks 0 and 1).
  [[nodiscard]] double probability(std::uint64_t rank) const noexcept;

  // zeta(n, theta) = the sum of 1 / i^theta over i = 1..n, added from the smallest term up.
  [[nodiscard]] double zeta(std::uint64_t n) const noexcept;

 private:
  std::uint64_t items_;
  double theta_;
  double zetan_;
  double alpha_;      // 1 / (1 - theta)
  double eta_;        // the approximation's scale, chosen so rank 2 starts where rank 1 ends
  double rank1_cut_;  // 1 + 0.5^theta: below this, u * zetan picks rank 1
};

}  // namespace coreshard::loadgen
