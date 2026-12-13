// The keyspace: string values with optional expiry, expired lazily on access (spec M1 task 7).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace coreshard::store {

// expire_at_ms for a key that never expires. Like Redis, any negative value means "no expiry".
inline constexpr std::int64_t kNoExpiry = -1;

// What a key maps to: its bytes, and when it expires (Unix ms).
struct Value {
  std::string bytes{};
  std::int64_t expire_at_ms = kNoExpiry;
};

// True if a key with this expiry time has expired at `now_ms`. As in Redis, a key is still alive
// at exactly its expiry time and gone one millisecond later.
[[nodiscard]] constexpr bool expired(std::int64_t expire_at_ms, std::int64_t now_ms) noexcept {
  return expire_at_ms >= 0 && now_ms > expire_at_ms;
}

// The keyspace, behind the verbs M5's Dict will offer (find, insert_or_assign, erase, size,
// clear), so that M5 can replace std::unordered_map without touching the command handlers.
//
// Calls that read a key take the time as an argument instead of holding a Clock: the caller's
// loop has already read it, and in M3 several threads, each with its own clock, share one table.
//
// Lazy expiry: every access checks the key's expiry time, and an expired key is deleted there and
// then and treated as missing. Active expiry arrives in M5.
class Store {
 public:
  Store() = default;
  Store(const Store&) = delete;  // a whole keyspace: copying one is always a mistake
  Store& operator=(const Store&) = delete;
  Store(Store&&) noexcept = default;
  Store& operator=(Store&&) noexcept = default;
  ~Store() = default;

  // The value of `key` if it's live at `now_ms`, else nullptr. The pointer stays valid until the
  // next call that inserts or removes keys; changes made through it keep the key's expiry time.
  [[nodiscard]] Value* find(std::string_view key, std::int64_t now_ms);

  // Sets `key` to `value`, replacing the bytes and expiry time it had, as SET does.
  Value& insert_or_assign(std::string_view key, Value value);

  // Removes `key`. True if it was live at `now_ms`; an expired key is removed too, but reported as
  // missing, as DEL does.
  bool erase(std::string_view key, std::int64_t now_ms);

  // Keys held, including expired ones that no access has reached yet. Redis's DBSIZE counts
  // those too, until expiry gets to them.
  [[nodiscard]] std::size_t size() const noexcept { return table_.size(); }

  void clear() noexcept { table_.clear(); }

 private:
  // Lets find() take a string_view without building a std::string first (C++20 heterogeneous
  // lookup, which needs both the hash and the equality to be transparent).
  struct KeyHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view key) const noexcept {
      return std::hash<std::string_view>{}(key);
    }
  };

  std::unordered_map<std::string, Value, KeyHash, std::equal_to<>> table_;
};

}  // namespace coreshard::store
