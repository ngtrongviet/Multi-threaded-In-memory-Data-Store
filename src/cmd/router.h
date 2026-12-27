// Routing in sn mode (spec M4 task 4): which shard owns a key, how a multi-key command splits into
// one part per shard (scatter), and how the parts' replies combine into one (gather). Pure
// functions of the command table's metadata: nothing here knows what a handler does.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "cmd/table.h"
#include "util/hash.h"

namespace coreshard::cmd {

// Shards are numbered 0..N-1 and N is at most 64 (server.h), so a shard fits in 16 bits.
using ShardId = std::uint16_t;

// The shard that owns `key`: the high 32 bits of XXH3, modulo the shard count, the same bits M3
// uses for stripes. Each shard's own hash table (M5) indexes buckets by the low bits, which stay
// independent of the shard this way.
[[nodiscard]] inline ShardId shard_of_hash(std::uint64_t hash, std::size_t shards) noexcept {
  return static_cast<ShardId>((hash >> 32U) % shards);
}

[[nodiscard]] inline ShardId shard_of(std::string_view key, std::size_t shards) noexcept {
  return shard_of_hash(hash_key(key), shards);
}

// A multi-key command splits into units: a key and the arguments that travel with it, key_step
// arguments from each key index (MSET's unit is a key and its value). True if `argc` arguments,
// the name included, form whole units. MSET with an unpaired key doesn't, and must not be split:
// its handler reports the error instead.
[[nodiscard]] bool splits_into_units(const CommandSpec& spec, std::size_t argc) noexcept;

// For a kMultikey command that splits_into_units(): appends to `out` the shard of each unit, in
// argument order.
void unit_shards(const CommandSpec& spec, Args args, std::size_t shards, std::vector<ShardId>& out);

// Calls push(arg) for each argument of the part of a split command that `shard` runs: the
// command's name, then every unit that shard owns, in argument order. `units` is unit_shards().
template <typename Push>
void for_each_part_arg(const CommandSpec& spec, Args args, std::span<const ShardId> units,
                       ShardId shard, Push push) {
  push(args.front());
  const auto step = static_cast<std::size_t>(spec.key_step);
  std::size_t at = static_cast<std::size_t>(spec.first_key);
  for (const ShardId owner : units) {
    if (owner == shard) {
      for (std::size_t i = at; i < at + step; ++i) {
        push(args[i]);
      }
    }
    at += step;
  }
}

// Combines the replies of a split command's parts into the client's reply, appended to `out`.
// `parts` holds one reply per shard, indexed by shard; shards without a part have an empty
// string. `units` is unit_shards() (only kKeyOrder needs it). If a part is an error, the first
// such error (by shard) is the reply. A part that isn't the reply its command should give is a
// bug: debug builds assert, release builds reply with an error rather than send garbage.
void gather(Gather how, std::span<const std::string> parts, std::span<const ShardId> units,
            std::string& out);

}  // namespace coreshard::cmd
