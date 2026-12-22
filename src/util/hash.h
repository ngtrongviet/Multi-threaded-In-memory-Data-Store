// The key hash (spec §4): XXH3, 64 bits. The high 32 bits pick a key's stripe (M3) and later its
// shard (M4); the low bits are left to the hash table's buckets (M5), which index by
// `hash & (size - 1)`. Taking both from the same bits would leave each stripe's table using only
// the buckets whose low bits match the stripe's number.
#pragma once

#include <cstdint>
#include <string_view>

// XXH_INLINE_ALL compiles xxHash into every file that includes this header, so the hash can be
// inlined. It must be defined wherever xxhash.h is included: include xxhash.h only through here.
#define XXH_INLINE_ALL
#include <xxhash.h>

namespace coreshard {

[[nodiscard]] inline std::uint64_t hash_key(std::string_view key) noexcept {
  return XXH3_64bits(key.data(), key.size());
}

}  // namespace coreshard
