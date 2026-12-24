#include "store/striped_store.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "util/hash.h"

namespace coreshard::store {

StripedStore::StripedStore(std::size_t stripes) : stripes_(stripes) {
  if (stripes == 0) {
    throw std::invalid_argument("a striped store needs at least one stripe");
  }
}

std::size_t StripedStore::stripe_of(std::string_view key) const noexcept {
  return stripe_of_hash(hash_key(key));
}

TimerReport StripedStore::run_timers(TimerShare share, std::int64_t now_ms, bool idle) {
  using std::chrono::steady_clock;
  constexpr std::chrono::milliseconds kBudget{1};  // per kind of work (spec §3, step 6)
  assert(share.count > 0 && share.index < share.count);
  TimerReport report;
  const Deadline expiry_deadline = steady_clock::now() + kBudget;
  std::optional<Deadline> rehash_deadline;  // the rehash budget starts with the first rehash
  for (std::size_t i = share.index; i < stripes_.size(); i += share.count) {
    Stripe& stripe = stripes_[i];
    const std::lock_guard lock(stripe.mutex);
    if (stripe.table.expire_due(now_ms, expiry_deadline)) {
      report.work_left = true;
    }
    if (idle && stripe.table.rehashing()) {
      if (!rehash_deadline) {
        rehash_deadline = steady_clock::now() + kBudget;
      }
      stripe.table.rehash_until(*rehash_deadline);
    }
    if (stripe.table.rehashing()) {
      report.work_left = true;
    }
    if (const std::optional<std::int64_t> next = stripe.table.next_expiry_ms();
        next && (!report.next_expiry_ms || *next < *report.next_expiry_ms)) {
      report.next_expiry_ms = next;
    }
  }
  return report;
}

StripedStore::Guard::~Guard() {
  if (all_) {
    for (Stripe& stripe : store_->stripes_) {
      stripe.mutex.unlock();
    }
  } else if (locked_) {
    for (const std::uint32_t stripe : stripes()) {
      store_->stripes_[stripe].mutex.unlock();
    }
  }
}

void StripedStore::Guard::add(std::string_view key) {
  assert(!locked_ && !all_);
  const auto stripe = static_cast<std::uint32_t>(store_->stripe_of(key));
  if (overflow_.empty() && inline_count_ < kInline) {
    inline_[inline_count_++] = stripe;
    return;
  }
  if (overflow_.empty()) {
    overflow_.assign(inline_.begin(), inline_.end());
  }
  overflow_.push_back(stripe);
}

void StripedStore::Guard::lock() {
  assert(!locked_ && !all_);
  const std::span<std::uint32_t> added =
      overflow_.empty() ? std::span(inline_).first(inline_count_) : std::span(overflow_);
  std::ranges::sort(added);
  const auto distinct =
      static_cast<std::size_t>(std::ranges::unique(added).begin() - added.begin());
  if (overflow_.empty()) {
    inline_count_ = distinct;
  } else {
    overflow_.resize(distinct);
  }
  for (const std::uint32_t stripe : stripes()) {  // ascending: the one order every thread uses
    store_->stripes_[stripe].mutex.lock();
  }
  locked_ = true;
}

void StripedStore::Guard::lock_all() {
  assert(!locked_ && !all_);
  for (Stripe& stripe : store_->stripes_) {
    stripe.mutex.lock();
  }
  all_ = true;
}

Entry* StripedStore::Guard::find(std::string_view key, std::int64_t now_ms) {
  return table_of(key).find(key, now_ms);
}

Entry& StripedStore::Guard::insert_or_assign(std::string_view key, std::string value,
                                             std::int64_t expire_at_ms) {
  return table_of(key).insert_or_assign(key, std::move(value), expire_at_ms);
}

void StripedStore::Guard::set_expiry(Entry& entry, std::int64_t expire_at_ms) {
  table_of_hash(entry.hash()).set_expiry(entry, expire_at_ms);
}

bool StripedStore::Guard::erase(std::string_view key, std::int64_t now_ms) {
  return table_of(key).erase(key, now_ms);
}

std::size_t StripedStore::Guard::size() const noexcept {
  assert(all_);
  std::size_t keys = 0;
  for (const Stripe& stripe : store_->stripes_) {
    keys += stripe.table.size();
  }
  return keys;
}

void StripedStore::Guard::clear() noexcept {
  assert(all_);
  for (Stripe& stripe : store_->stripes_) {
    stripe.table.clear();
  }
}

Store& StripedStore::Guard::table_of(std::string_view key) const {
  return table_of_hash(hash_key(key));
}

Store& StripedStore::Guard::table_of_hash(std::uint64_t hash) const {
  const std::size_t stripe = store_->stripe_of_hash(hash);
  assert(holds(stripe) && "a key outside the command's locked stripes: wrong key positions?");
  return store_->stripes_[stripe].table;
}

bool StripedStore::Guard::holds(std::size_t stripe) const noexcept {
  return all_ || (locked_ && std::ranges::binary_search(stripes(), stripe));
}

std::span<const std::uint32_t> StripedStore::Guard::stripes() const noexcept {
  if (overflow_.empty()) {
    return std::span(inline_).first(inline_count_);
  }
  return overflow_;
}

}  // namespace coreshard::store
