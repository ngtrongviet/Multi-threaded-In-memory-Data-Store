// What each request is (spec M6 task 3; bench/workloads.yaml names the mixes): a command mix of
// GET, SET and MGET, keys from a uniform or Zipf distribution over the preloaded key ids, and
// fixed-size values. Requests go straight into a connection's output buffer as RESP arrays.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "loadgen/rng.h"
#include "loadgen/zipf.h"

namespace coreshard::loadgen {

// Relative weights: {get 95, set 5} is workload B. MGET asks for `mget_keys` keys at once.
struct Mix {
  unsigned get = 0;
  unsigned set = 0;
  unsigned mget = 0;
  unsigned mget_keys = 10;

  [[nodiscard]] unsigned total() const noexcept { return get + set + mget; }
};

// "get:95,set:5" or "mget:100" -> Mix (mget_keys stays 10). Throws std::invalid_argument.
[[nodiscard]] Mix parse_mix(std::string_view text);

enum class Distribution : std::uint8_t { Uniform, Zipf };

// The data every run preloads: ids first..first + count - 1, named prefix + id in decimal
// ("key:1"), as memtier names them with --key-prefix=key: and --key-minimum=1.
struct KeySpace {
  std::uint64_t first = 1;
  std::uint64_t count = 1'000'000;
  std::string prefix = "key:";
};

struct WorkloadSpec {
  Mix mix{.get = 95, .set = 5};
  KeySpace keys;
  Distribution distribution = Distribution::Uniform;
  double zipf_theta = 0.99;
  std::size_t value_size = 64;
};

// Builds requests. One per run, shared by every thread: append() only changes the caller's Rng.
class Workload {
 public:
  explicit Workload(WorkloadSpec spec);

  // Appends one request to `out`.
  void append_request(std::string& out, Rng& rng) const;
  // Appends SET for one key id, with this workload's value: the preload.
  void append_set(std::string& out, std::uint64_t id) const;

  [[nodiscard]] std::uint64_t next_key(Rng& rng) const noexcept;
  [[nodiscard]] const WorkloadSpec& spec() const noexcept { return spec_; }

 private:
  void append_key(std::string& out, std::uint64_t id) const;

  WorkloadSpec spec_;
  std::string value_;
  std::unique_ptr<const Zipfian> zipf_;  // set when the distribution is Zipf
};

}  // namespace coreshard::loadgen
