// Latency recording (spec M6 task 2): an owned HdrHistogram. Each load-generator thread records
// into its own, with no locks or atomics on the hot path, and the main thread merges them once the
// run is over.
#pragma once

#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

struct hdr_histogram;

namespace coreshard::loadgen {

class Histogram {
 public:
  // Nanoseconds from 1 ns to 10 minutes, at 3 significant digits: every value is kept to within
  // 0.1%. A run lasts 70 s and drains for at most a few seconds more, so no latency it can measure
  // is out of range; longer values would be clamped to 10 minutes, still counted.
  static constexpr std::int64_t kHighestNs = std::int64_t{600} * 1'000'000'000;

  Histogram();
  Histogram(const Histogram&) = delete;
  Histogram& operator=(const Histogram&) = delete;
  Histogram(Histogram&& other) noexcept : histogram_(std::exchange(other.histogram_, nullptr)) {}
  Histogram& operator=(Histogram&& other) noexcept;
  ~Histogram();

  // Values below 1 ns count as 1 ns, above kHighestNs as kHighestNs.
  void record(std::int64_t ns) noexcept;

  // Adds every value recorded in `other`. Both cover the same range, so nothing is dropped.
  void merge(const Histogram& other);

  [[nodiscard]] std::int64_t count() const noexcept;
  [[nodiscard]] std::int64_t min() const noexcept;  // 0 when empty, like max()
  [[nodiscard]] std::int64_t max() const noexcept;
  [[nodiscard]] double mean() const noexcept;
  [[nodiscard]] double stddev() const noexcept;
  // The value at a percentile in [0, 100]; 0 when empty.
  [[nodiscard]] std::int64_t at_percentile(double percentile) const noexcept;

  // HdrHistogram's percentile distribution (the .hgrm format), values divided by `divisor`:
  // 1000 writes microseconds. Returns false if the write failed.
  bool write_hgrm(std::FILE* out, double divisor) const;

  // Every bucket that holds values, as (highest equivalent value, count). Two histograms that
  // recorded the same values have the same buckets, which is what the merge test compares.
  [[nodiscard]] std::vector<std::pair<std::int64_t, std::int64_t>> buckets() const;

 private:
  hdr_histogram* histogram_ = nullptr;
};

}  // namespace coreshard::loadgen
