// Key and keyspace commands from the spec's Scope: DEL, EXISTS, EXPIRE, PEXPIRE, TTL, PTTL,
// PERSIST, DBSIZE, FLUSHALL. Replies follow Redis 7, as in strings.cpp.
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

#include "cmd/table.h"
#include "resp/writer.h"
#include "store/store.h"
#include "util/integer.h"

namespace coreshard::cmd {
namespace {

// Counts the keys it removed. An expired key is removed too but not counted, and a repeated key
// counts once, because the second time it is already gone.
void del_command(Args args, Context& ctx) {
  const std::int64_t now = ctx.clock.now_ms();
  std::int64_t removed = 0;
  for (const std::string_view key : args.subspan(1)) {
    if (ctx.store.erase(key, now)) {
      ++removed;
    }
  }
  resp::write_integer(ctx.out, removed);
}

// Counts the arguments that name a live key, so a repeated key counts each time.
void exists_command(Args args, Context& ctx) {
  const std::int64_t now = ctx.clock.now_ms();
  std::int64_t found = 0;
  for (const std::string_view key : args.subspan(1)) {
    if (ctx.store.find(key, now) != nullptr) {
      ++found;
    }
  }
  resp::write_integer(ctx.out, found);
}

// EXPIRE key seconds / PEXPIRE key milliseconds. Replies 1 if the key exists, else 0. The amount
// may be zero or negative: a deadline that is already due deletes the key at once. Note the
// asymmetry with lazy expiry, also Redis's: a key is still alive at exactly its expiry time, yet
// a deadline equal to now deletes it. Redis 7's NX/XX/GT/LT options are outside the spec's scope,
// hence an arity of exactly 3.
void set_expiry(Args args, Context& ctx, bool in_seconds, std::string_view command) {
  const std::optional<std::int64_t> amount = parse_int64(args[2]);
  if (!amount) {
    resp::write_error(ctx.out, kErrNotInteger);
    return;
  }
  std::int64_t ttl_ms = *amount;
  if (in_seconds) {
    constexpr std::int64_t kMaxSeconds = std::numeric_limits<std::int64_t>::max() / 1000;
    constexpr std::int64_t kMinSeconds = std::numeric_limits<std::int64_t>::min() / 1000;
    if (ttl_ms > kMaxSeconds || ttl_ms < kMinSeconds) {
      reply_invalid_expire_time(ctx.out, command);
      return;
    }
    ttl_ms *= 1000;
  }
  const std::int64_t now = ctx.clock.now_ms();
  const std::optional<std::int64_t> deadline = checked_add(now, ttl_ms);
  if (!deadline) {
    reply_invalid_expire_time(ctx.out, command);
    return;
  }
  store::Entry* const entry = ctx.store.find(args[1], now);
  if (entry == nullptr) {
    resp::write_integer(ctx.out, 0);
    return;
  }
  if (*deadline <= now) {
    // Never store a deadline in the past: a negative one would read as "no expiry".
    ctx.store.erase(args[1], now);
  } else {
    ctx.store.set_expiry(*entry, *deadline);
  }
  resp::write_integer(ctx.out, 1);
}

void expire_command(Args args, Context& ctx) { set_expiry(args, ctx, true, "expire"); }

void pexpire_command(Args args, Context& ctx) { set_expiry(args, ctx, false, "pexpire"); }

// TTL / PTTL: -2 for a missing key, -1 for a key without expiry, otherwise the time left: PTTL
// in milliseconds, TTL in seconds rounded to the nearest second, as Redis's (ms + 500) / 1000
// does. The rounding here is written so that it cannot overflow.
void reply_time_left(Args args, Context& ctx, bool in_seconds) {
  const std::int64_t now = ctx.clock.now_ms();
  const store::Entry* const entry = ctx.store.find(args[1], now);
  if (entry == nullptr) {
    resp::write_integer(ctx.out, -2);
    return;
  }
  if (entry->expire_at_ms() < 0) {  // any negative expiry time means none (expiry.h)
    resp::write_integer(ctx.out, -1);
    return;
  }
  const std::int64_t left_ms = entry->expire_at_ms() - now;  // >= 0, since the key is alive
  resp::write_integer(ctx.out,
                      in_seconds ? left_ms / 1000 + (left_ms % 1000 >= 500 ? 1 : 0) : left_ms);
}

void ttl_command(Args args, Context& ctx) { reply_time_left(args, ctx, true); }

void pttl_command(Args args, Context& ctx) { reply_time_left(args, ctx, false); }

// Removes the key's TTL. Replies 1 if there was one to remove, else 0 (no key, or no TTL).
void persist_command(Args args, Context& ctx) {
  store::Entry* const entry = ctx.store.find(args[1], ctx.clock.now_ms());
  if (entry == nullptr || entry->expire_at_ms() < 0) {
    resp::write_integer(ctx.out, 0);
    return;
  }
  ctx.store.set_expiry(*entry, store::kNoExpiry);
  resp::write_integer(ctx.out, 1);
}

// Counts expired keys that nothing has touched yet, as Redis's DBSIZE does (store.h).
void dbsize_command(Args /*args*/, Context& ctx) {
  resp::write_integer(ctx.out, static_cast<std::int64_t>(ctx.store.size()));
}

void flushall_command(Args /*args*/, Context& ctx) {
  ctx.store.clear();
  resp::write_ok(ctx.out);
}

// Arity, flags and key positions as in Redis's command table, except where noted above.
// FLUSHALL's optional SYNC/ASYNC argument is outside the spec's scope, hence an arity of 1.
constexpr auto kCommands = std::to_array<CommandSpec>({
    {.name = "del",
     .arity = -2,
     .flags = kWrite | kMultikey,
     .first_key = 1,
     .last_key = -1,
     .key_step = 1,
     .gather = Gather::kSum,
     .handler = del_command},
    {.name = "exists",
     .arity = -2,
     .flags = kReadonly | kMultikey,
     .first_key = 1,
     .last_key = -1,
     .key_step = 1,
     .gather = Gather::kSum,
     .handler = exists_command},
    {.name = "expire",
     .arity = 3,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = expire_command},
    {.name = "pexpire",
     .arity = 3,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = pexpire_command},
    {.name = "ttl",
     .arity = 2,
     .flags = kReadonly,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = ttl_command},
    {.name = "pttl",
     .arity = 2,
     .flags = kReadonly,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = pttl_command},
    {.name = "persist",
     .arity = 2,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = persist_command},
    {.name = "dbsize",
     .arity = 1,
     .flags = kReadonly,
     .gather = Gather::kSum,
     .handler = dbsize_command},
    {.name = "flushall",
     .arity = 1,
     .flags = kWrite,
     .gather = Gather::kOk,
     .handler = flushall_command},
});

}  // namespace

void add_key_commands(CommandTable& table) {
  for (const CommandSpec& spec : kCommands) {
    table.add(spec);
  }
}

}  // namespace coreshard::cmd
