// Key expiry: what "expired" means (spec M1 task 7), and the min-heap of deadlines that active
// expiry works through, earliest first (spec M5 task 5).
#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace coreshard::store {

// expire_at_ms for a key that never expires. Like Redis, any negative value means "no expiry".
inline constexpr std::int64_t kNoExpiry = -1;

// True if a key with this expiry time has expired at `now_ms`. As in Redis, a key is still alive
// at exactly its expiry time and gone one millisecond later.
[[nodiscard]] constexpr bool expired(std::int64_t expire_at_ms, std::int64_t now_ms) noexcept {
  return expire_at_ms >= 0 && now_ms > expire_at_ms;
}

// One deadline: a key, and the ttl_version its entry had when the deadline was set.
struct ExpiryItem {
  std::int64_t expire_at_ms;
  std::uint64_t ttl_version;
  std::string key;
};

// Deadlines in a binary min-heap. Changing a key's TTL doesn't search the heap for the old item:
// it pushes a new one, and the old one goes stale. Whoever pops an item checks that its key still
// exists with the same ttl_version (lazy invalidation). Store decides when to rebuild.
class ExpiryHeap {
 public:
  void push(std::int64_t expire_at_ms, std::string_view key, std::uint64_t ttl_version);

  [[nodiscard]] bool empty() const noexcept { return items_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return items_.size(); }

  // The earliest deadline. Not on an empty heap.
  [[nodiscard]] const ExpiryItem& top() const noexcept {
    assert(!items_.empty());
    return items_.front();
  }

  // Removes the earliest deadline and returns it. Not on an empty heap.
  ExpiryItem pop() noexcept;

  void clear() noexcept { items_.clear(); }

  // Keeps the items `keep` returns true for and drops the others, then restores the heap order:
  // O(n) calls of `keep`, no allocation.
  template <typename Keep>
  void rebuild(Keep keep) {
    std::erase_if(items_, [&keep](const ExpiryItem& item) { return !keep(item); });
    std::ranges::make_heap(items_, Later{});
  }

 private:
  // std's heap algorithms keep the greatest element in front, by the order they're given. Calling
  // a later deadline "less" puts the earliest one in front.
  struct Later {
    bool operator()(const ExpiryItem& a, const ExpiryItem& b) const noexcept {
      return a.expire_at_ms > b.expire_at_ms;
    }
  };

  std::vector<ExpiryItem> items_;
};

}  // namespace coreshard::store
