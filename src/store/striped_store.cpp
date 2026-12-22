#include "store/striped_store.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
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
  return static_cast<std::size_t>((hash_key(key) >> 32U) % stripes_.size());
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

Value* StripedStore::Guard::find(std::string_view key, std::int64_t now_ms) {
  return table_of(key).find(key, now_ms);
}

Value& StripedStore::Guard::insert_or_assign(std::string_view key, Value value) {
  return table_of(key).insert_or_assign(key, std::move(value));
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
  const std::size_t stripe = store_->stripe_of(key);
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
