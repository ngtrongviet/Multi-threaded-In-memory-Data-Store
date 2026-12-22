// What a key maps to, and when it expires.
#pragma once

#include <cstdint>
#include <string>

namespace coreshard::store {

// expire_at_ms for a key that never expires. Like Redis, any negative value means "no expiry".
inline constexpr std::int64_t kNoExpiry = -1;

// A key's bytes, and when it expires (Unix ms).
struct Value {
  std::string bytes{};
  std::int64_t expire_at_ms = kNoExpiry;
};

// True if a key with this expiry time has expired at `now_ms`. As in Redis, a key is still alive
// at exactly its expiry time and gone one millisecond later.
[[nodiscard]] constexpr bool expired(std::int64_t expire_at_ms, std::int64_t now_ms) noexcept {
  return expire_at_ms >= 0 && now_ms > expire_at_ms;
}

}  // namespace coreshard::store
