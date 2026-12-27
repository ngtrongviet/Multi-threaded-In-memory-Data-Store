#include "store/dict.h"

#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include "util/hash.h"

namespace coreshard::store {

namespace {

constexpr std::size_t kInitialBuckets = 4;  // Redis's DICT_HT_INITIAL_SIZE
// rehash_until() reads the clock once per this many buckets: often enough to stop within a few
// microseconds of its deadline, rarely enough that the clock costs nothing.
constexpr std::size_t kBucketsPerClockCheck = 128;

}  // namespace

Dict::Dict(Dict&& other) noexcept
    : tables_(std::move(other.tables_)),
      rehash_index_(std::exchange(other.rehash_index_, kNotRehashing)),
      ttl_versions_(other.ttl_versions_) {
  other.tables_ = {};  // the moved-from arrays still hold the old sizes and counts
}

Dict& Dict::operator=(Dict&& other) noexcept {
  if (this != &other) {
    clear();
    tables_ = std::move(other.tables_);
    other.tables_ = {};
    rehash_index_ = std::exchange(other.rehash_index_, kNotRehashing);
    ttl_versions_ = other.ttl_versions_;
  }
  return *this;
}

Entry* Dict::find(std::string_view key) noexcept {
  const std::uint64_t hash = hash_key(key);
  rehash_step();
  return lookup(hash, key);
}

std::pair<Entry*, bool> Dict::insert_or_assign(std::string_view key, std::string value) {
  const std::uint64_t hash = hash_key(key);
  rehash_step();
  if (Entry* const found = lookup(hash, key); found != nullptr) {
    found->value_ = std::move(value);  // during a rehash it may still be in ht[0]: updated there
    return {found, false};
  }
  if (!rehashing() && tables_[0].used >= tables_[0].size) {
    grow();  // load factor 1 (spec M5 task 2)
  }
  std::unique_ptr<Entry> owned(new Entry(hash, key, std::move(value)));
  Table& table = tables_[rehashing() ? 1 : 0];  // during a rehash, new keys go to ht[1]
  Entry*& head = table.bucket(hash);
  owned->next_ = head;
  head = owned.release();
  ++table.used;
  return {head, true};
}

bool Dict::erase(std::string_view key) noexcept {
  const std::uint64_t hash = hash_key(key);
  rehash_step();
  for (Table& table : tables_) {
    if (table.size == 0) {
      continue;
    }
    // `link` points at whichever pointer leads to the current entry, so unlinking needs no
    // special case for the head of the bucket.
    for (Entry** link = &table.bucket(hash); *link != nullptr; link = &(*link)->next_) {
      Entry* const entry = *link;
      if (entry->hash_ == hash && entry->key_ == key) {
        *link = entry->next_;
        --table.used;
        delete entry;
        finish_if_drained();
        return true;
      }
    }
  }
  return false;
}

void Dict::erase(Entry& entry) noexcept {
  for (Table& table : tables_) {
    if (table.size == 0) {
      continue;
    }
    for (Entry** link = &table.bucket(entry.hash_); *link != nullptr; link = &(*link)->next_) {
      if (*link == &entry) {
        *link = entry.next_;
        --table.used;
        delete &entry;
        finish_if_drained();
        return;
      }
    }
  }
  assert(false && "Dict::erase(Entry&) of an entry this Dict doesn't hold");
}

void Dict::set_ttl(Entry& entry, std::int64_t expire_at_ms) noexcept {
  entry.expire_at_ms_ = expire_at_ms;
  // A counter for the whole Dict, not one per entry. An entry's own counter would start again at
  // 0 when its key is deleted and set again, and a stale heap item of the old key could then match
  // the new key's version and expire it at the old time.
  entry.ttl_version_ = ++ttl_versions_;
}

void Dict::clear() noexcept {
  for (Table& table : tables_) {
    for (std::size_t i = 0; i < table.size; ++i) {
      Entry* entry = table.buckets[i].head;
      while (entry != nullptr) {
        Entry* const next = entry->next_;
        delete entry;
        entry = next;
      }
    }
    table = Table{};
  }
  rehash_index_ = kNotRehashing;
}

void Dict::rehash_step() noexcept {
  if (!rehashing()) {
    return;
  }
  Table& from = tables_[0];
  Table& to = tables_[1];
  assert(rehash_index_ < from.size);
  // Move the whole bucket: relink each entry at the head of its bucket in ht[1]. Its hash is
  // stored, so nothing is hashed again, and no entry is copied or reallocated.
  Entry* entry = std::exchange(from.buckets[rehash_index_].head, nullptr);
  while (entry != nullptr) {
    Entry* const next = entry->next_;
    Entry*& head = to.bucket(entry->hash_);
    entry->next_ = head;
    head = entry;
    --from.used;
    ++to.used;
    entry = next;
  }
  ++rehash_index_;
  finish_if_drained();
}

bool Dict::rehash_until(Deadline deadline) noexcept {
  while (rehashing()) {
    for (std::size_t i = 0; i < kBucketsPerClockCheck && rehashing(); ++i) {
      rehash_step();
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      break;
    }
  }
  return rehashing();
}

Dict::Buckets Dict::allocate(std::size_t count) {
  // calloc rather than new Bucket[count](). For a big array glibc maps fresh pages, which the
  // kernel hands over already zeroed, so nothing is written now. new[]() would write every byte
  // first: 128 MiB for 16M buckets, tens of milliseconds inside one insert, the very stall that
  // the incremental rehash exists to avoid. Each page is instead zeroed on first touch, spread
  // over the rehash. (calloc's zero bytes read as null pointers on every platform coreshard
  // builds for, and C++20 lets the array of buckets come into being implicitly in that memory.)
  void* const memory = std::calloc(count, sizeof(Bucket));
  if (memory == nullptr) {
    throw std::bad_alloc();
  }
  return Buckets(static_cast<Bucket*>(memory));
}

void Dict::prefetch_bucket(std::uint64_t hash) const noexcept {
  for (const Table& table : tables_) {
    if (table.size != 0) {
      __builtin_prefetch(&table.buckets[hash & (table.size - 1)]);  // the Bucket bucket() reads
    }
  }
}

void Dict::prefetch_entry(std::uint64_t hash) const noexcept {
  for (const Table& table : tables_) {
    if (table.size != 0) {
      if (const Entry* const first = table.bucket(hash); first != nullptr) {
        __builtin_prefetch(first);
      }
    }
  }
}

Entry* Dict::lookup(std::uint64_t hash, std::string_view key) const noexcept {
  // ht[0] first, then ht[1], which is empty unless a rehash is under way. A bucket of ht[0] that
  // has already moved is empty, so looking in it costs one load.
  for (const Table& table : tables_) {
    if (table.size == 0) {
      continue;
    }
    for (Entry* entry = table.bucket(hash); entry != nullptr; entry = entry->next_) {
      if (entry->hash_ == hash && entry->key_ == key) {
        return entry;
      }
    }
  }
  return nullptr;
}

void Dict::grow() {
  if (tables_[0].size == 0) {
    tables_[0] = Table{.buckets = allocate(kInitialBuckets), .size = kInitialBuckets, .used = 0};
    return;
  }
  const std::size_t size = tables_[0].size * 2;
  tables_[1] = Table{.buckets = allocate(size), .size = size, .used = 0};
  rehash_index_ = 0;
}

void Dict::finish_rehash() noexcept {
  tables_[0] = std::move(tables_[1]);  // frees ht[0]'s array, now empty
  tables_[1] = Table{};
  rehash_index_ = kNotRehashing;
}

void Dict::finish_if_drained() noexcept {
  // "When ht[0] is empty, free it and swap the tables" (spec M5 task 3). An erase can empty it
  // before the last buckets are visited: the rest are empty too, so the rehash is over.
  if (rehashing() && tables_[0].used == 0) {
    finish_rehash();
  }
}

}  // namespace coreshard::store
