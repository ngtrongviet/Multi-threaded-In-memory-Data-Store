#include "loadgen/zipf.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace coreshard::loadgen {

Zipfian::Zipfian(std::uint64_t items, double theta) : items_(items), theta_(theta) {
  if (items < 2) {
    throw std::invalid_argument("Zipfian: needs at least 2 items");
  }
  if (!(theta > 0.0 && theta < 1.0)) {
    throw std::invalid_argument("Zipfian: theta must be greater than 0 and less than 1");
  }
  zetan_ = zeta(items);
  alpha_ = 1.0 / (1.0 - theta);
  const double zeta2 = zeta(2);
  eta_ = (1.0 - std::pow(2.0 / static_cast<double>(items), 1.0 - theta)) / (1.0 - zeta2 / zetan_);
  rank1_cut_ = 1.0 + std::pow(0.5, theta);
}

std::uint64_t Zipfian::next(Rng& rng) const noexcept {
  const double u = rng.uniform01();
  const double uz = u * zetan_;
  if (uz < 1.0) {
    return 0;  // probability 1 / zetan
  }
  if (uz < rank1_cut_) {
    return 1;  // probability 0.5^theta / zetan
  }
  const double scaled = static_cast<double>(items_) * std::pow(eta_ * u - eta_ + 1.0, alpha_);
  return std::min(static_cast<std::uint64_t>(scaled), items_ - 1);
}

double Zipfian::probability(std::uint64_t rank) const noexcept {
  return 1.0 / (std::pow(static_cast<double>(rank + 1), theta_) * zetan_);
}

double Zipfian::zeta(std::uint64_t n) const noexcept {
  double sum = 0.0;
  for (std::uint64_t i = n; i >= 1; --i) {
    sum += 1.0 / std::pow(static_cast<double>(i), theta_);
  }
  return sum;
}

}  // namespace coreshard::loadgen
