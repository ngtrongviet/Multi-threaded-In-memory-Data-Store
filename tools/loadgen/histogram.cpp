#include "loadgen/histogram.h"

#include <hdr/hdr_histogram.h>

#include <algorithm>
#include <new>
#include <stdexcept>

namespace coreshard::loadgen {

Histogram::Histogram() {
  if (hdr_init(1, kHighestNs, 3, &histogram_) != 0) {
    throw std::bad_alloc();  // hdr_init only fails to allocate
  }
}

Histogram& Histogram::operator=(Histogram&& other) noexcept {
  if (this != &other) {
    hdr_close(histogram_);
    histogram_ = std::exchange(other.histogram_, nullptr);
  }
  return *this;
}

Histogram::~Histogram() { hdr_close(histogram_); }

void Histogram::record(std::int64_t ns) noexcept {
  hdr_record_value(histogram_, std::clamp<std::int64_t>(ns, 1, kHighestNs));
}

void Histogram::merge(const Histogram& other) {
  if (hdr_add(histogram_, other.histogram_) != 0) {
    throw std::logic_error("Histogram::merge dropped values: the ranges differ");
  }
}

std::int64_t Histogram::count() const noexcept { return hdr_total_count(histogram_); }
std::int64_t Histogram::min() const noexcept { return hdr_min(histogram_); }
std::int64_t Histogram::max() const noexcept { return hdr_max(histogram_); }
double Histogram::mean() const noexcept { return hdr_mean(histogram_); }
double Histogram::stddev() const noexcept { return hdr_stddev(histogram_); }

std::int64_t Histogram::at_percentile(double percentile) const noexcept {
  return hdr_value_at_percentile(histogram_, percentile);
}

bool Histogram::write_hgrm(std::FILE* out, double divisor) const {
  // hdr_percentiles_print takes a non-const pointer but only iterates over the counts.
  return hdr_percentiles_print(const_cast<hdr_histogram*>(histogram_), out, 5, divisor, CLASSIC) ==
         0;
}

std::vector<std::pair<std::int64_t, std::int64_t>> Histogram::buckets() const {
  std::vector<std::pair<std::int64_t, std::int64_t>> out;
  hdr_iter iter{};
  hdr_iter_recorded_init(&iter, histogram_);
  while (hdr_iter_next(&iter)) {
    out.emplace_back(iter.highest_equivalent_value, iter.count);
  }
  return out;
}

}  // namespace coreshard::loadgen
