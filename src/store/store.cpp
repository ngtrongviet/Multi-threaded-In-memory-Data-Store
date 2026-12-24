#include "store/store.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace coreshard::store {

namespace {

// expire_due() reads the clock once per this many popped items.
constexpr std::size_t kItemsPerClockCheck = 16;

}  // namespace

Entry* Store::find(std::string_view key, std::int64_t now_ms) {
  Entry* const entry = dict_.find(key);
  if (entry != nullptr && expired(entry->expire_at_ms(), now_ms)) {
    remove(*entry);  // lazy expiry: the first access after the deadline deletes the key
    return nullptr;
  }
  return entry;
}

Entry& Store::insert_or_assign(std::string_view key, std::string value, std::int64_t expire_at_ms) {
  Entry& entry = *dict_.insert_or_assign(key, std::move(value)).first;
  track(entry, expire_at_ms);  // SET replaces the expiry time too, or removes it
  return entry;
}

void Store::set_expiry(Entry& entry, std::int64_t expire_at_ms) { track(entry, expire_at_ms); }

bool Store::erase(std::string_view key, std::int64_t now_ms) {
  Entry* const entry = dict_.find(key);
  if (entry == nullptr) {
    return false;
  }
  const bool live = !expired(entry->expire_at_ms(), now_ms);
  remove(*entry);
  return live;
}

void Store::clear() noexcept {
  dict_.clear();
  heap_.clear();
  keys_with_expiry_ = 0;
}

bool Store::expire_due(std::int64_t now_ms, Deadline deadline) {
  std::size_t popped = 0;
  while (!heap_.empty() && expired(heap_.top().expire_at_ms, now_ms)) {
    if (++popped % kItemsPerClockCheck == 0 && std::chrono::steady_clock::now() >= deadline) {
      return true;
    }
    const ExpiryItem item = heap_.pop();
    Entry* const entry = dict_.find(item.key);
    if (entry != nullptr && entry->ttl_version() == item.ttl_version) {
      remove(*entry);  // the key's current deadline: it has expired
    }
    // Otherwise the item was stale: the key is gone, or its TTL changed after this was pushed.
  }
  return false;
}

std::optional<std::int64_t> Store::next_expiry_ms() const noexcept {
  if (heap_.empty()) {
    return std::nullopt;
  }
  return heap_.top().expire_at_ms;
}

void Store::track(Entry& entry, std::int64_t expire_at_ms) {
  const bool had = entry.expire_at_ms() >= 0;
  const bool has = expire_at_ms >= 0;
  if (!had && !has) {
    return;  // no expiry before or after: the heap has nothing to do with this key
  }
  // Every change bumps the version, so whatever item the old deadline left in the heap is stale.
  dict_.set_ttl(entry, has ? expire_at_ms : kNoExpiry);
  if (has) {
    heap_.push(expire_at_ms, entry.key(), entry.ttl_version());
  }
  if (has != had) {
    if (has) {
      ++keys_with_expiry_;
    } else {
      --keys_with_expiry_;
    }
  }
  rebuild_if_mostly_stale();
}

void Store::remove(Entry& entry) noexcept {
  if (entry.expire_at_ms() >= 0) {
    --keys_with_expiry_;  // its current item goes stale: the key is gone
  }
  dict_.erase(entry);
  rebuild_if_mostly_stale();
}

void Store::rebuild_if_mostly_stale() noexcept {
  // Each key with an expiry time has exactly one current item, so the heap holds
  // keys_with_expiry_ current items and the rest are stale. More than half stale: rebuild.
  //
  // The rebuild is O(heap) lookups, all at once. Each rebuild removes at least as many stale items
  // as it keeps, and each stale item came from one TTL change or delete, so the cost per change
  // stays O(1) on average. It is not spread out like the rehash: DESIGN.md lists that.
  if (heap_.size() <= 2 * keys_with_expiry_) {
    return;
  }
  heap_.rebuild([this](const ExpiryItem& item) {
    const Entry* const entry = dict_.find(item.key);
    return entry != nullptr && entry->ttl_version() == item.ttl_version;
  });
}

}  // namespace coreshard::store
