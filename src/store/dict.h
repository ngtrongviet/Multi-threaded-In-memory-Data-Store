// The keyspace's hash table (spec M5 tasks 1-4): chained, with two bucket arrays, Redis's design.
// When the table fills up, it doesn't rehash every key at once, which stops the world for as long
// as that takes: it allocates a second array twice the size and moves one bucket per operation,
// plus more while the event loop is idle, so no single command pays for the whole move.
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "store/expiry.h"

namespace coreshard::store {

// A point in monotonic time by which a piece of background work must stop.
using Deadline = std::chrono::steady_clock::time_point;

// One key. Each entry is allocated on its own and never moves: a rehash relinks it into the other
// bucket array. So an Entry* stays valid until its key is erased, however much the table grows.
class Entry {
 public:
  Entry(const Entry&) = delete;
  Entry& operator=(const Entry&) = delete;
  Entry(Entry&&) = delete;
  Entry& operator=(Entry&&) = delete;
  ~Entry() = default;

  [[nodiscard]] std::uint64_t hash() const noexcept { return hash_; }
  [[nodiscard]] std::string_view key() const noexcept { return key_; }
  // The key's bytes. Commands change them in place (INCR, APPEND); the table never looks at them.
  [[nodiscard]] std::string& value() noexcept { return value_; }
  [[nodiscard]] const std::string& value() const noexcept { return value_; }
  // When the key expires (Unix ms), or kNoExpiry. Only Dict::set_ttl() changes it.
  [[nodiscard]] std::int64_t expire_at_ms() const noexcept { return expire_at_ms_; }
  // A new number on every TTL change: how the expiry heap tells this key's current deadline from
  // stale ones (expiry.h).
  [[nodiscard]] std::uint64_t ttl_version() const noexcept { return ttl_version_; }

 private:
  friend class Dict;

  Entry(std::uint64_t hash, std::string_view key, std::string value)
      : hash_(hash), key_(key), value_(std::move(value)) {}

  // The spec's layout. The full 64-bit hash is kept, so a rehash never hashes a key again, and a
  // lookup compares hashes before it compares bytes.
  std::uint64_t hash_;
  std::string key_;
  std::string value_;
  std::int64_t expire_at_ms_ = kNoExpiry;
  std::uint64_t ttl_version_ = 0;
  Entry* next_ = nullptr;  // the next entry in the same bucket
};

class Dict {
 public:
  Dict() noexcept = default;
  Dict(const Dict&) = delete;  // a whole keyspace: copying one is always a mistake
  Dict& operator=(const Dict&) = delete;
  Dict(Dict&& other) noexcept;
  Dict& operator=(Dict&& other) noexcept;
  ~Dict() { clear(); }

  // The entry for `key`, or nullptr. Like insert_or_assign() and erase(key), it first moves one
  // bucket to the new array if a rehash is under way.
  [[nodiscard]] Entry* find(std::string_view key) noexcept;

  // Sets `key` to `value`. A new key starts without an expiry time; an existing one keeps its
  // own. Returns the entry, and true if the key was inserted.
  std::pair<Entry*, bool> insert_or_assign(std::string_view key, std::string value);

  // Removes `key`. True if it was there.
  bool erase(std::string_view key) noexcept;
  // Hints for a lookup to come of a key with this hash_key() (M7's --prefetch): ask the memory
  // for its bucket now; once that has had time to arrive, for the first entry of the bucket's
  // chain. They read only what a lookup reads and change nothing, the rehash included.
  void prefetch_bucket(std::uint64_t hash) const noexcept;
  void prefetch_entry(std::uint64_t hash) const noexcept;
  // Removes an entry that find() or insert_or_assign() returned, without comparing keys again.
  void erase(Entry& entry) noexcept;

  // Sets the entry's expiry time, and gives it a ttl_version that no entry of this Dict had before,
  // not even one of the same key that was deleted and inserted again.
  void set_ttl(Entry& entry, std::int64_t expire_at_ms) noexcept;

  [[nodiscard]] std::size_t size() const noexcept { return tables_[0].used + tables_[1].used; }

  // Deletes every key and frees both bucket arrays.
  void clear() noexcept;

  [[nodiscard]] bool rehashing() const noexcept { return rehash_index_ != kNotRehashing; }

  // Moves one bucket, if a rehash is under way.
  void rehash_step() noexcept;

  // The event loop's idle work (spec M5 task 3): moves buckets until the rehash is over or
  // `deadline` has passed. True if the rehash isn't over.
  bool rehash_until(Deadline deadline) noexcept;

  // Introspection, for tests: the bucket count of ht[0] or ht[1] (0 if unallocated), and, during
  // a rehash, the next ht[0] bucket to move.
  [[nodiscard]] std::size_t bucket_count(std::size_t table) const noexcept {
    return tables_.at(table).size;
  }
  [[nodiscard]] std::size_t rehash_index() const noexcept { return rehash_index_; }

 private:
  struct Bucket {
    Entry* head;  // the first entry of the bucket's chain, or nullptr
  };
  struct FreeBuckets {
    void operator()(Bucket* buckets) const noexcept { std::free(buckets); }
  };
  using Buckets = std::unique_ptr<Bucket[], FreeBuckets>;

  struct Table {
    Buckets buckets;
    std::size_t size = 0;  // a power of two; 0 until the first insert
    std::size_t used = 0;  // entries

    // Bucket index = the hash's low bits (spec M5 task 1); shards and stripes use the high bits.
    [[nodiscard]] Entry*& bucket(std::uint64_t hash) const noexcept {
      return buckets[hash & (size - 1)].head;
    }
  };

  static constexpr std::size_t kNotRehashing = std::numeric_limits<std::size_t>::max();

  [[nodiscard]] static Buckets allocate(std::size_t count);
  [[nodiscard]] Entry* lookup(std::uint64_t hash, std::string_view key) const noexcept;
  void grow();
  void finish_rehash() noexcept;
  void finish_if_drained() noexcept;

  std::array<Table, 2> tables_;  // ht[0], and ht[1] while a rehash is under way
  std::size_t rehash_index_ = kNotRehashing;
  std::uint64_t ttl_versions_ = 0;  // the last ttl_version given out
};

}  // namespace coreshard::store
