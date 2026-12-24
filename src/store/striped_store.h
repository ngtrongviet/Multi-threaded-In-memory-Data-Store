// Locked mode's keyspace (spec M3 task 3): one table shared by every event-loop thread, split into
// stripes. Each stripe is a mutex and the table of the keys that hash to it, so threads working on
// keys in different stripes never wait for each other. The striped-lock design is the baseline
// that M4's shared-nothing mode must beat.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "store/dict.h"
#include "store/keyspace.h"
#include "store/store.h"

namespace coreshard::store {

// The stripes whose timers one event-loop thread runs: every `count`-th stripe from `index`.
struct TimerShare {
  std::size_t index = 0;
  std::size_t count = 1;
};

// What a round of timers found.
struct TimerReport {
  bool work_left = false;                      // expired keys left over, or a rehash under way
  std::optional<std::int64_t> next_expiry_ms;  // the earliest deadline in the share's heaps
};

class StripedStore {
 public:
  class Guard;

  // The spec sizes it at 64 stripes per thread. Throws std::invalid_argument for 0.
  explicit StripedStore(std::size_t stripes);

  [[nodiscard]] std::size_t stripe_count() const noexcept { return stripes_.size(); }

  // The stripe holding `key`: (XXH3(key) >> 32) % stripe_count(). The high half of the hash, so the
  // low bits stay free for the buckets of each stripe's Dict (dict.h).
  [[nodiscard]] std::size_t stripe_of(std::string_view key) const noexcept;
  [[nodiscard]] std::size_t stripe_of_hash(std::uint64_t hash) const noexcept {
    return static_cast<std::size_t>((hash >> 32U) % stripes_.size());
  }

  // A guard holding every stripe. execute() locks per command; this is for tests and tools.
  [[nodiscard]] Guard lock_all();

  // Locked mode's timers (spec M5 tasks 3 and 6), for one thread's share of the stripes, one
  // stripe locked at a time: active expiry, within a 1 ms budget, and when `idle`, incremental
  // rehash, within another. Stripes belong to every thread, so each thread looks after a share.
  TimerReport run_timers(TimerShare share, std::int64_t now_ms, bool idle);

 private:
  // alignas(64): a cache line each, so two threads locking neighbouring stripes don't make the
  // line holding both mutexes bounce between their cores (false sharing).
  struct alignas(64) Stripe {
    std::mutex mutex;
    Store table;
  };
  static_assert(alignof(Stripe) == 64 && sizeof(Stripe) % 64 == 0);

  std::vector<Stripe> stripes_;  // sized once; a mutex can't move, and never needs to
};

// The stripes one command holds, and its only way to the keys in them (spec M3 task 4). Add the
// command's keys, then lock(): each of their stripes is locked once, in ascending order. Every
// command locks in that same order, so no two can each hold a stripe the other is waiting for:
// no deadlock. lock_all() takes every stripe, in the same order, for DBSIZE and FLUSHALL. The
// destructor unlocks. A guard serves one command on one thread: it can't be copied or moved.
class StripedStore::Guard final : public Keyspace {
 public:
  struct AllStripes {};

  explicit Guard(StripedStore& store) noexcept : store_(&store) {}
  Guard(StripedStore& store, AllStripes /*tag*/) : store_(&store) { lock_all(); }
  Guard(const Guard&) = delete;
  Guard& operator=(const Guard&) = delete;
  Guard(Guard&&) = delete;
  Guard& operator=(Guard&&) = delete;
  ~Guard();

  // Before lock(): the stripe holding `key` will be locked. Repeats are harmless.
  void add(std::string_view key);
  // Locks the stripes of the added keys, once each, in ascending order. Nothing added: no locks.
  void lock();
  // Locks every stripe, in ascending order.
  void lock_all();

  // The Keyspace verbs, each in its key's stripe. A key whose stripe this guard didn't lock means a
  // wrong key position in the command table: asserted in debug builds, a data race otherwise.
  [[nodiscard]] Entry* find(std::string_view key, std::int64_t now_ms) override;
  Entry& insert_or_assign(std::string_view key, std::string value,
                          std::int64_t expire_at_ms) override;
  void set_expiry(Entry& entry, std::int64_t expire_at_ms) override;
  bool erase(std::string_view key, std::int64_t now_ms) override;
  // These two need lock_all().
  [[nodiscard]] std::size_t size() const noexcept override;
  void clear() noexcept override;

 private:
  static constexpr std::size_t kInline = 16;  // stripes held without a heap allocation

  [[nodiscard]] Store& table_of(std::string_view key) const;
  [[nodiscard]] Store& table_of_hash(std::uint64_t hash) const;
  [[nodiscard]] bool holds(std::size_t stripe) const noexcept;
  [[nodiscard]] std::span<const std::uint32_t> stripes() const noexcept;

  StripedStore* store_;
  std::array<std::uint32_t, kInline> inline_{};  // the added stripes, while there are few
  std::vector<std::uint32_t> overflow_;  // all of them once a command names more than kInline keys
  std::size_t inline_count_ = 0;
  bool locked_ = false;
  bool all_ = false;
};

inline StripedStore::Guard StripedStore::lock_all() { return Guard(*this, Guard::AllStripes{}); }

}  // namespace coreshard::store
