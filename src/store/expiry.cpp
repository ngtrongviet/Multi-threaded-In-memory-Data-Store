#include "store/expiry.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace coreshard::store {

void ExpiryHeap::push(std::int64_t expire_at_ms, std::string_view key, std::uint64_t ttl_version) {
  items_.push_back(ExpiryItem{
      .expire_at_ms = expire_at_ms, .ttl_version = ttl_version, .key = std::string(key)});
  std::ranges::push_heap(items_, Later{});
}

ExpiryItem ExpiryHeap::pop() noexcept {
  assert(!items_.empty());
  std::ranges::pop_heap(items_, Later{});
  ExpiryItem earliest = std::move(items_.back());
  items_.pop_back();
  return earliest;
}

}  // namespace coreshard::store
