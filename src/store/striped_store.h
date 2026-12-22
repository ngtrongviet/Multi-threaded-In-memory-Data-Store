// Locked mode's keyspace (spec M3 task 3): one table shared by every event-loop thread, split into
// stripes. Each stripe is a mutex and the table of the keys that hash to it, so threads working on
// keys in different stripes never wait for each other. The striped-lock design is the baseline
// that M4's shared-nothing mode must beat.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

#include "store/keyspace.h"
#include "store/store.h"
#include "store/value.h"

namespace coreshard::store {

class StripedStore {
 public:
  class Guard;

  // The spec sizes it at 64 stripes per thread. Throws std::invalid_argument for 0.
  explicit StripedStore(std::size_t stripes);

  [[nodiscard]] std::size_t stripe_count() const noexcept { return stripes_.size(); }

  // The stripe holding `key`: (XXH3(key) >> 32) % stripe_count(). The high half of the hash, so the
  // low bits stay free for the buckets of each stripe's table (util/hash.h).
  [[nodiscard]] std::size_t stripe_of(std::string_view key) const noexcept;

  // A guard holding every stripe. execute() locks per command; this is for tests and tools.
  [[nodiscard]] Guard lock_all();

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
  [[nodiscard]] Value* find(std::string_view key, std::int64_t now_ms) override;
  Value& insert_or_assign(std::string_view key, Value value) override;
  bool erase(std::string_view key, std::int64_t now_ms) override;
  // These two need lock_all().
  [[nodiscard]] std::size_t size() const noexcept override;
  void clear() noexcept override;

 private:
  static constexpr std::size_t kInline = 16;  // stripes held without a heap allocation

  [[nodiscard]] Store& table_of(std::string_view key) const;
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
