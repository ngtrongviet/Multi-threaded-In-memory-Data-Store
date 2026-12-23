// Micro-benchmarks for the keyspace's hash table (spec M5 task 8): Dict against
// std::unordered_map and absl::flat_hash_map.
//
//   build/release/bench/micro/dict_bench [Google Benchmark flags, e.g. --benchmark_filter=Growth]
//
// Insert/<table>/<n>: build a table of n keys from empty, growth included; items/s is inserts/s.
// Find/<table>/<n>:   look up keys of a table of n keys in random order; items/s is lookups/s.
// Growth/<table>/<n>: insert n keys into an empty table and time every insert into an
//                     HdrHistogram: the p50_ns, p99_ns, p99.9_ns and max_ns counters show what a
//                     resize costs the one insert that pays for it.
//
// Every table hashes with the same function, XXH3 (util/hash.h), so the numbers compare the tables
// and not their hash functions. Keys are "key:0000000042" (14 bytes) and values 8 bytes: both fit
// in std::string's inline buffer, so no table pays for allocating them. Dict's finds run on a
// table whose rehash is over, as it is once its loop has been idle; absl's comparison is compiled
// in when CMake fetched abseil (CORESHARD_BENCH_ABSL).
#include <benchmark/benchmark.h>
#include <hdr/hdr_histogram.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#if CORESHARD_BENCH_ABSL
#include <absl/container/flat_hash_map.h>
#endif

#include "store/dict.h"
#include "util/hash.h"

namespace {

constexpr std::string_view kValue = "12345678";

// The same hash for every table. Transparent, so lookups take a string_view.
struct KeyHash {
  using is_transparent = void;
  std::size_t operator()(std::string_view key) const noexcept {
    return static_cast<std::size_t>(coreshard::hash_key(key));
  }
};

class DictTable {
 public:
  void insert(std::string_view key, std::string_view value) {
    dict_.insert_or_assign(key, std::string(value));
  }
  [[nodiscard]] const std::string* find(std::string_view key) {
    const coreshard::store::Entry* const entry = dict_.find(key);
    return entry == nullptr ? nullptr : &entry->value();
  }
  void settle() { dict_.rehash_until(coreshard::store::Deadline::max()); }

 private:
  coreshard::store::Dict dict_;
};

template <typename Map>
class MapTable {
 public:
  void insert(std::string_view key, std::string_view value) {
    map_.insert_or_assign(std::string(key), std::string(value));
  }
  [[nodiscard]] const std::string* find(std::string_view key) {
    const auto it = map_.find(key);
    return it == map_.end() ? nullptr : &it->second;
  }
  void settle() {}

 private:
  Map map_;
};

using StdTable = MapTable<std::unordered_map<std::string, std::string, KeyHash, std::equal_to<>>>;
#if CORESHARD_BENCH_ABSL
using AbslTable = MapTable<absl::flat_hash_map<std::string, std::string, KeyHash, std::equal_to<>>>;
#endif

// key:0000000000, key:0000000001, ...: generated once, as many as the largest n asks for.
const std::vector<std::string>& keys(std::size_t n) {
  static std::vector<std::string> all;
  while (all.size() < n) {
    std::array<char, 16> text{};
    const int length = std::snprintf(text.data(), text.size(), "key:%010zu", all.size());
    all.emplace_back(text.data(), static_cast<std::size_t>(length));
  }
  return all;
}

// 0 .. n-1 in a fixed random order, for lookups that land all over the table.
std::vector<std::uint32_t> shuffled(std::size_t n) {
  std::vector<std::uint32_t> order(n);
  std::iota(order.begin(), order.end(), 0U);
  std::shuffle(order.begin(), order.end(), std::mt19937_64(42));
  return order;
}

// Building a 10M-key table takes seconds, and Google Benchmark calls a benchmark function more
// than once: the last table built is kept for the next call. Only one, to bound the memory used.
struct BuiltTable {
  const void* type = nullptr;
  std::size_t n = 0;
  std::shared_ptr<void> table;
};
BuiltTable cache;

template <typename Table>
Table& built(std::size_t n) {
  static const char tag = 0;
  if (cache.type != &tag || cache.n != n) {
    cache = BuiltTable{};  // free the previous table before building the next
    auto table = std::make_shared<Table>();
    const std::vector<std::string>& names = keys(n);
    for (std::size_t i = 0; i < n; ++i) {
      table->insert(names[i], kValue);
    }
    table->settle();
    cache = BuiltTable{.type = &tag, .n = n, .table = table};
  }
  return *static_cast<Table*>(cache.table.get());
}

class Histogram {
 public:
  Histogram() {
    // 1 ns to 60 s, three significant figures.
    if (hdr_init(1, std::int64_t{60'000'000'000}, 3, &histogram_) != 0) {
      throw std::runtime_error("hdr_init failed");
    }
  }
  Histogram(const Histogram&) = delete;
  Histogram& operator=(const Histogram&) = delete;
  Histogram(Histogram&&) = delete;
  Histogram& operator=(Histogram&&) = delete;
  ~Histogram() { hdr_close(histogram_); }

  void record(std::int64_t nanoseconds) { hdr_record_value(histogram_, nanoseconds); }
  [[nodiscard]] double at_percentile(double percentile) const {
    return static_cast<double>(hdr_value_at_percentile(histogram_, percentile));
  }
  [[nodiscard]] double max() const { return static_cast<double>(hdr_max(histogram_)); }

 private:
  hdr_histogram* histogram_ = nullptr;
};

template <typename Table>
void insert_benchmark(benchmark::State& state) {
  const auto n = static_cast<std::size_t>(state.range(0));
  const std::vector<std::string>& names = keys(n);
  for (auto _ : state) {
    auto table = std::make_unique<Table>();
    for (std::size_t i = 0; i < n; ++i) {
      table->insert(names[i], kValue);
    }
    Table* raw = table.get();
    benchmark::DoNotOptimize(raw);
    state.PauseTiming();
    table.reset();  // freeing the keys is not part of inserting them
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * state.range(0));
}

template <typename Table>
void find_benchmark(benchmark::State& state) {
  const auto n = static_cast<std::size_t>(state.range(0));
  const std::vector<std::string>& names = keys(n);
  Table& table = built<Table>(n);
  const std::vector<std::uint32_t> order = shuffled(n);
  std::size_t i = 0;
  for (auto _ : state) {
    const std::string* value = table.find(names[order[i]]);
    benchmark::DoNotOptimize(value);
    if (++i == n) {
      i = 0;
    }
  }
  state.SetItemsProcessed(state.iterations());
}

template <typename Table>
void growth_benchmark(benchmark::State& state) {
  using std::chrono::steady_clock;
  const auto n = static_cast<std::size_t>(state.range(0));
  const std::vector<std::string>& names = keys(n);
  for (auto _ : state) {
    Histogram latency;
    auto table = std::make_unique<Table>();
    for (std::size_t i = 0; i < n; ++i) {
      const steady_clock::time_point start = steady_clock::now();
      table->insert(names[i], kValue);
      const steady_clock::time_point end = steady_clock::now();
      latency.record(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
    }
    state.counters["p50_ns"] = latency.at_percentile(50.0);
    state.counters["p99_ns"] = latency.at_percentile(99.0);
    state.counters["p99.9_ns"] = latency.at_percentile(99.9);
    state.counters["max_ns"] = latency.max();
    state.PauseTiming();
    table.reset();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * state.range(0));
}

template <typename Table>
void register_table(const std::string& name) {
  benchmark::RegisterBenchmark("Insert/" + name, insert_benchmark<Table>)
      ->Arg(1'000)
      ->Arg(1'000'000)
      ->Arg(10'000'000);
  benchmark::RegisterBenchmark("Find/" + name, find_benchmark<Table>)
      ->Arg(1'000)
      ->Arg(1'000'000)
      ->Arg(10'000'000);
  benchmark::RegisterBenchmark("Growth/" + name, growth_benchmark<Table>)
      ->Arg(10'000'000)
      ->Iterations(1)
      ->Unit(benchmark::kMillisecond);
}

}  // namespace

int main(int argc, char** argv) {
  register_table<DictTable>("Dict");
  register_table<StdTable>("std::unordered_map");
#if CORESHARD_BENCH_ABSL
  register_table<AbslTable>("absl::flat_hash_map");
#endif
  benchmark::Initialize(&argc, argv);
  if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
    return 1;
  }
  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  return 0;
}
