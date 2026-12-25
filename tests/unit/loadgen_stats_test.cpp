// The statistics the load generator rests on (spec M6 tests): Zipf's rank-1 frequency, the
// Poisson schedule's mean and coefficient of variation, and merging per-thread histograms. Each is
// checked against theory to within 1%, over enough draws that chance stays several standard
// deviations inside that. The seeds are fixed, so every run draws the same numbers.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "loadgen/histogram.h"
#include "loadgen/rng.h"
#include "loadgen/schedule.h"
#include "loadgen/zipf.h"

namespace {

using coreshard::loadgen::derive_seed;
using coreshard::loadgen::Histogram;
using coreshard::loadgen::PoissonSchedule;
using coreshard::loadgen::Rng;
using coreshard::loadgen::Zipfian;

TEST(LoadgenRng, OneSeedGivesOneSequence) {
  Rng first(42);
  Rng again(42);
  Rng other(43);
  int differences = 0;
  for (int i = 0; i < 1000; ++i) {
    const std::uint64_t value = first.next();
    EXPECT_EQ(value, again.next());
    differences += value != other.next() ? 1 : 0;
  }
  EXPECT_EQ(differences, 1000);
  // Each stream of a run gets its own seed: neighbouring connections must not share a sequence.
  EXPECT_NE(derive_seed(1, {0, 0, 1}), derive_seed(1, {0, 1, 1}));
  EXPECT_NE(derive_seed(1, {0, 0, 1}), derive_seed(1, {0, 0, 2}));
  EXPECT_NE(derive_seed(1, {0, 0, 1}), derive_seed(2, {0, 0, 1}));
}

TEST(LoadgenRng, UniformDrawsCoverTheirRangeEvenly) {
  Rng rng(7);
  std::array<int, 10> counts{};
  constexpr int kDraws = 1'000'000;
  for (int i = 0; i < kDraws; ++i) {
    const double u = rng.uniform01();
    ASSERT_GE(u, 0.0);
    ASSERT_LT(u, 1.0);
    const std::uint64_t value = rng.below(counts.size());
    ASSERT_LT(value, counts.size());
    ++counts[value];
  }
  for (const int count : counts) {
    EXPECT_NEAR(count, kDraws / 10.0, kDraws / 10.0 * 0.02);  // 2%: about 7 standard deviations
  }
}

// Spec M6 test: "the rank-1 frequency over 10M draws is within 1% of theory". Rank 2 too: the
// method makes the two most frequent ranks exact, and approximates only from rank 3 on.
TEST(LoadgenZipf, RankOneFrequencyOverTenMillionDrawsMatchesTheory) {
  constexpr std::uint64_t kItems = 1'000'000;
  constexpr int kDraws = 10'000'000;
  for (const double theta : {0.9, 0.99}) {
    const Zipfian zipf(kItems, theta);
    Rng rng(derive_seed(11, {static_cast<std::uint64_t>(theta * 100)}));
    std::array<int, 2> top{};
    std::uint64_t highest = 0;
    for (int i = 0; i < kDraws; ++i) {
      const std::uint64_t rank = zipf.next(rng);
      highest = std::max(highest, rank);
      if (rank < top.size()) {
        ++top[rank];
      }
    }
    ASSERT_LT(highest, kItems) << "theta " << theta;
    for (std::uint64_t rank = 0; rank < top.size(); ++rank) {
      const double expected = zipf.probability(rank);
      const double seen = static_cast<double>(top[rank]) / kDraws;
      EXPECT_NEAR(seen, expected, 0.01 * expected) << "theta " << theta << ", rank " << rank + 1;
    }
  }
}

TEST(LoadgenZipf, TheoryIsADistribution) {
  const Zipfian zipf(100'000, 0.99);
  double total = 0.0;
  for (std::uint64_t rank = 0; rank < zipf.items(); ++rank) {
    total += zipf.probability(rank);
  }
  EXPECT_NEAR(total, 1.0, 1e-9);
  EXPECT_THROW(Zipfian(1000, 1.0), std::invalid_argument);  // theta must stay below 1
  EXPECT_THROW(Zipfian(1000, 0.0), std::invalid_argument);
  EXPECT_THROW(Zipfian(1, 0.5), std::invalid_argument);
}

// Spec M6 test: "the mean and coefficient of variation of the inter-arrival times are each within
// 1% of theory". An exponential distribution's standard deviation equals its mean: CV 1.
TEST(LoadgenPoisson, GapsHaveThePoissonMeanAndCoefficientOfVariation) {
  constexpr double kRate = 250'000.0;  // 4 us apart: a busy connection
  constexpr int kGaps = 10'000'000;
  PoissonSchedule schedule(kRate, Rng(derive_seed(3, {})));
  // Welford's running mean and variance, which don't lose precision over ten million gaps.
  double mean = 0.0;
  double sum_squares = 0.0;
  double previous = 0.0;
  for (int i = 1; i <= kGaps; ++i) {
    const double gap = schedule.next_ns() - previous;
    previous = schedule.next_ns();
    schedule.advance();
    ASSERT_GE(gap, 0.0);
    const double delta = gap - mean;
    mean += delta / i;
    sum_squares += delta * (gap - mean);
  }
  const double expected_mean = 1e9 / kRate;
  const double cv = std::sqrt(sum_squares / (kGaps - 1)) / mean;
  EXPECT_NEAR(mean, expected_mean, 0.01 * expected_mean);
  EXPECT_NEAR(cv, 1.0, 0.01);
  EXPECT_DOUBLE_EQ(schedule.mean_gap_ns(), expected_mean);
  EXPECT_THROW(PoissonSchedule(0.0, Rng(1)), std::invalid_argument);
}

// Spec M6 test: "merging per-thread histograms gives the same result as recording everything
// into one". Values span nine orders of magnitude, so every bucket size is exercised.
TEST(LoadgenHistogram, MergedPerThreadHistogramsEqualOneHistogram) {
  constexpr int kThreads = 8;
  constexpr int kValues = 1'000'000;
  Rng rng(5);
  std::vector<Histogram> per_thread(kThreads);
  Histogram everything;
  for (int i = 0; i < kValues; ++i) {
    const double magnitude = std::pow(10.0, 9.0 * rng.uniform01());  // 1 ns to 1 s
    const auto value = static_cast<std::int64_t>(magnitude);
    per_thread[rng.below(kThreads)].record(value);
    everything.record(value);
  }
  Histogram merged;
  for (const Histogram& histogram : per_thread) {
    merged.merge(histogram);
  }
  EXPECT_EQ(merged.count(), kValues);
  EXPECT_EQ(merged.count(), everything.count());
  EXPECT_EQ(merged.min(), everything.min());
  EXPECT_EQ(merged.max(), everything.max());
  EXPECT_DOUBLE_EQ(merged.mean(), everything.mean());
  EXPECT_DOUBLE_EQ(merged.stddev(), everything.stddev());
  for (const double percentile : {0.0, 50.0, 90.0, 99.0, 99.9, 99.99, 100.0}) {
    EXPECT_EQ(merged.at_percentile(percentile), everything.at_percentile(percentile))
        << "p" << percentile;
  }
  EXPECT_EQ(merged.buckets(), everything.buckets());
}

TEST(LoadgenHistogram, OutOfRangeValuesAreClampedAndCounted) {
  Histogram histogram;
  histogram.record(0);
  histogram.record(-5);
  histogram.record(Histogram::kHighestNs * 2);
  EXPECT_EQ(histogram.count(), 3);
  EXPECT_EQ(histogram.min(), 1);
  // Within HdrHistogram's 3 significant digits of the highest trackable value.
  EXPECT_NEAR(static_cast<double>(histogram.max()), static_cast<double>(Histogram::kHighestNs),
              Histogram::kHighestNs * 0.001);
}

}  // namespace
