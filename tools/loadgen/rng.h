// Deterministic random numbers for the load generator (spec M6: every distribution "with fixed
// seeds"). xoshiro256** (Blackman and Vigna, 2018), seeded through splitmix64. std::mt19937_64
// would be deterministic too, but the standard library's distributions are not: libstdc++ and
// libc++ may turn the same bits into different numbers. So the conversions below are written
// out, and one seed means one sequence of keys and send times on every machine.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>

namespace coreshard::loadgen {

// splitmix64: one step of a 64-bit counter-based mixer. Spreads a seed over a generator's state,
// and derives independent seeds for each thread and connection from the run's one seed.
[[nodiscard]] constexpr std::uint64_t splitmix64(std::uint64_t& state) noexcept {
  std::uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31U);
}

// A seed for one stream of a run: (run seed, thread, connection, purpose) -> a 64-bit seed. Each
// field goes through the mixer, so neighbouring connections get unrelated streams.
[[nodiscard]] constexpr std::uint64_t derive_seed(std::uint64_t seed,
                                                  std::initializer_list<std::uint64_t> path) {
  std::uint64_t state = seed;
  std::uint64_t mixed = splitmix64(state);
  for (const std::uint64_t field : path) {
    state ^= field * 0xd1342543de82ef95ULL;
    mixed = splitmix64(state);
  }
  return mixed;
}

class Rng {
 public:
  explicit constexpr Rng(std::uint64_t seed) noexcept {
    for (auto& word : state_) {
      word = splitmix64(seed);
    }
  }

  constexpr std::uint64_t next() noexcept {
    const std::uint64_t result = rotl(state_[1] * 5, 7) * 9;
    const std::uint64_t shifted = state_[1] << 17U;
    state_[2] ^= state_[0];
    state_[3] ^= state_[1];
    state_[1] ^= state_[2];
    state_[0] ^= state_[3];
    state_[2] ^= shifted;
    state_[3] = rotl(state_[3], 45);
    return result;
  }

  // Uniform in [0, 1): the top 53 bits as a fraction, so every value is a multiple of 2^-53.
  double uniform01() noexcept { return static_cast<double>(next() >> 11U) * 0x1.0p-53; }

  // Uniform in [0, n) for 0 < n < 2^53. Scaling a 53-bit fraction leaves each value's probability
  // within n / 2^53 of 1/n: for a million keys, a relative error under 10^-9.
  std::uint64_t below(std::uint64_t n) noexcept {
    const auto value = static_cast<std::uint64_t>(uniform01() * static_cast<double>(n));
    return std::min(value, n - 1);  // the product can round up to n when uniform01() is near 1
  }

  // Exponentially distributed with the given mean: the gaps between a Poisson process's events.
  // log1p(-u) for u in [0, 1) never takes the log of 0.
  double exponential(double mean) noexcept { return -mean * std::log1p(-uniform01()); }

 private:
  static constexpr std::uint64_t rotl(std::uint64_t value, int bits) noexcept {
    return (value << static_cast<unsigned>(bits)) | (value >> static_cast<unsigned>(64 - bits));
  }

  std::array<std::uint64_t, 4> state_{};
};

}  // namespace coreshard::loadgen
