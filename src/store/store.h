// The keyspace of one thread (sn mode) or one stripe (locked mode): a Dict, and the heap of
// deadlines that active expiry works through (spec M5 task 7).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "store/dict.h"
#include "store/expiry.h"
#include "store/keyspace.h"

namespace coreshard::store {

// Calls that read a key take the time as an argument instead of holding a Clock: the caller's loop
// has already read it, and in locked mode several threads, each with its own clock, share stripes.
//
// Two kinds of expiry. Lazy: every access checks the key's expiry time, and deletes an expired key
// there and then (spec M1 task 7). Active: expire_due() pops deadlines from the heap and deletes
// keys that nothing reads any more, so their memory comes back (spec M5 task 6).
//
// The heap holds one current item for every key with an expiry time; any other item is stale. A
// popped item counts only if its key exists with the same ttl_version. When more than half the
// items are stale, the heap is rebuilt from the current ones, so constant TTL changes can't make
// it grow without bound.
class Store final : public Keyspace {
 public:
  Store() = default;
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;
  Store(Store&&) noexcept = default;
  Store& operator=(Store&&) noexcept = default;
  ~Store() = default;

  [[nodiscard]] Entry* find(std::string_view key, std::int64_t now_ms) override;
  Entry& insert_or_assign(std::string_view key, std::string value,
                          std::int64_t expire_at_ms) override;
  void set_expiry(Entry& entry, std::int64_t expire_at_ms) override;
  bool erase(std::string_view key, std::int64_t now_ms) override;
  [[nodiscard]] std::size_t size() const noexcept override { return dict_.size(); }
  void clear() noexcept override;

  // Active expiry: deletes keys whose expiry time has passed at `now_ms`, earliest first, until
  // the earliest deadline left is still to come or `deadline` has passed. True if it stopped for
  // `deadline` with expired keys left.
  bool expire_due(std::int64_t now_ms, Deadline deadline);

  // The earliest deadline in the heap. It may be a stale one, so it says when to look next, not
  // that a key expires then.
  [[nodiscard]] std::optional<std::int64_t> next_expiry_ms() const noexcept;

  [[nodiscard]] bool rehashing() const noexcept { return dict_.rehashing(); }
  // Dict::prefetch_bucket() and prefetch_entry(): hints, for sn mode's --prefetch (M7).
  void prefetch_bucket(std::uint64_t hash) const noexcept { dict_.prefetch_bucket(hash); }
  void prefetch_entry(std::uint64_t hash) const noexcept { dict_.prefetch_entry(hash); }
  // Idle work: see Dict::rehash_until().
  bool rehash_until(Deadline deadline) noexcept { return dict_.rehash_until(deadline); }

  // For tests: items in the heap, stale ones included, and keys that have an expiry time.
  [[nodiscard]] std::size_t expiry_items() const noexcept { return heap_.size(); }
  [[nodiscard]] std::size_t keys_with_expiry() const noexcept { return keys_with_expiry_; }

 private:
  void track(Entry& entry, std::int64_t expire_at_ms);
  void remove(Entry& entry) noexcept;
  void rebuild_if_mostly_stale() noexcept;

  Dict dict_;
  ExpiryHeap heap_;
  std::size_t keys_with_expiry_ = 0;
};

}  // namespace coreshard::store
