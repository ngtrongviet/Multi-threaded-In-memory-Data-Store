// String commands from the spec's Scope: GET, SET with EX/PX/NX/XX, MGET, MSET, INCR, DECR,
// INCRBY, DECRBY, APPEND, STRLEN. Replies, error texts included, follow Redis 7, because M2's
// difftest compares them with real Redis.
#include <array>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "cmd/table.h"
#include "resp/parser.h"
#include "resp/writer.h"
#include "store/store.h"
#include "util/ascii.h"
#include "util/integer.h"
#include "util/version.h"  // kPlantedBug

namespace coreshard::cmd {
namespace {

void get_command(Args args, Context& ctx) {
  const store::Value* const value = ctx.store.find(args[1], ctx.clock.now_ms());
  if (value == nullptr) {
    resp::write_null_bulk(ctx.out);
  } else {
    resp::write_bulk(ctx.out, value->bytes);
  }
}

// SET key value [NX | XX] [EX seconds | PX milliseconds], options in any order and letter case.
// Redis checks the option syntax first, then the expiry time, then NX/XX; so does this, which is
// why "SET k v NX EX 0" is an error even when k exists. Redis's GET, KEEPTTL, EXAT and PXAT
// options are outside the spec's scope and get a syntax error here.
void set_command(Args args, Context& ctx) {
  enum class Condition : std::uint8_t { kAlways, kIfMissing, kIfPresent };  // -, NX, XX
  enum class Unit : std::uint8_t { kNone, kSeconds, kMilliseconds };        // -, EX, PX
  Condition condition = Condition::kAlways;
  Unit unit = Unit::kNone;
  std::string_view amount_arg;  // the argument after EX or PX
  for (std::size_t i = 3; i < args.size(); ++i) {
    const std::string_view option = args[i];
    const bool has_value = i + 1 < args.size();
    if (equals_ignore_case(option, "nx") && condition != Condition::kIfPresent) {
      condition = Condition::kIfMissing;
    } else if (equals_ignore_case(option, "xx") && condition != Condition::kIfMissing) {
      condition = Condition::kIfPresent;
    } else if (equals_ignore_case(option, "ex") && unit != Unit::kMilliseconds && has_value) {
      unit = Unit::kSeconds;
      amount_arg = args[++i];
    } else if (equals_ignore_case(option, "px") && unit != Unit::kSeconds && has_value) {
      unit = Unit::kMilliseconds;
      amount_arg = args[++i];
    } else {  // an unknown option, NX with XX, EX with PX, or EX/PX without a value
      resp::write_error(ctx.out, kErrSyntax);
      return;
    }
  }

  const std::int64_t now = ctx.clock.now_ms();
  std::int64_t expire_at_ms = store::kNoExpiry;
  if (unit != Unit::kNone) {
    const std::optional<std::int64_t> amount = parse_int64(amount_arg);
    if (!amount) {
      resp::write_error(ctx.out, kErrNotInteger);
      return;
    }
    // Redis's rules: the amount must be positive, and the deadline must fit in an int64. An
    // overflowing now + ttl would be undefined behaviour, so checked_add tests before adding.
    constexpr std::int64_t kMaxSeconds = std::numeric_limits<std::int64_t>::max() / 1000;
    if (*amount <= 0 || (unit == Unit::kSeconds && *amount > kMaxSeconds)) {
      reply_invalid_expire_time(ctx.out, "set");
      return;
    }
    const std::int64_t ttl_ms = unit == Unit::kSeconds ? *amount * 1000 : *amount;
    const std::optional<std::int64_t> deadline = checked_add(now, ttl_ms);
    if (!deadline) {
      reply_invalid_expire_time(ctx.out, "set");
      return;
    }
    expire_at_ms = *deadline;
  }

  if (condition != Condition::kAlways) {
    const bool exists = ctx.store.find(args[1], now) != nullptr;
    if (exists != (condition == Condition::kIfPresent)) {
      resp::write_null_bulk(ctx.out);  // NX found the key, or XX didn't
      return;
    }
  }
  // A new Value replaces the old one whole, so a SET without EX or PX also removes any TTL.
  ctx.store.insert_or_assign(
      args[1], store::Value{.bytes = std::string(args[2]), .expire_at_ms = expire_at_ms});
  resp::write_ok(ctx.out);
}

// One reply per key, in argument order: a repeated key is reported each time it appears.
void mget_command(Args args, Context& ctx) {
  const std::int64_t now = ctx.clock.now_ms();
  resp::write_array_header(ctx.out, args.size() - 1);
  for (const std::string_view key : args.subspan(1)) {
    const store::Value* const value = ctx.store.find(key, now);
    if (value == nullptr) {
      resp::write_null_bulk(ctx.out);
    } else {
      resp::write_bulk(ctx.out, value->bytes);
    }
  }
}

// MSET k1 v1 k2 v2 ...: the arity (-3) guarantees one pair; an unpaired key is checked here.
// Pairs apply left to right, so for a repeated key the last value wins. Each key loses its TTL,
// as with SET.
void mset_command(Args args, Context& ctx) {
  if (args.size() % 2 == 0) {
    reply_wrong_arity(ctx.out, "mset");
    return;
  }
  for (std::size_t i = 1; i < args.size(); i += 2) {
    ctx.store.insert_or_assign(args[i], store::Value{.bytes = std::string(args[i + 1])});
  }
  resp::write_ok(ctx.out);
}

// INCR, DECR, INCRBY and DECRBY: adds `delta` to the integer stored at `key`, a missing key
// counting as 0, and replies with the result. The value is updated in place, so the key keeps
// its TTL, as in Redis.
void add_to_integer(std::string_view key, std::int64_t delta, Context& ctx) {
  store::Value* const value = ctx.store.find(key, ctx.clock.now_ms());
  std::int64_t current = 0;
  if (value != nullptr) {
    const std::optional<std::int64_t> parsed = parse_int64(value->bytes);
    if (!parsed) {
      resp::write_error(ctx.out, kErrNotInteger);
      return;
    }
    current = *parsed;
  }
  const std::optional<std::int64_t> sum = checked_add(current, delta);
  if (!sum) {
    resp::write_error(ctx.out, "ERR increment or decrement would overflow");
    return;
  }
  std::array<char, 20> digits{};  // "-9223372036854775808", the longest int64, has 20 characters
  const auto [end, error] = std::to_chars(digits.data(), digits.data() + digits.size(), *sum);
  assert(error == std::errc{});
  const std::string_view text(digits.data(), static_cast<std::size_t>(end - digits.data()));
  if (value != nullptr) {
    value->bytes.assign(text);
  } else {
    ctx.store.insert_or_assign(key, store::Value{.bytes = std::string(text)});
  }
  resp::write_integer(ctx.out, *sum);
}

// kPlantedBug is false except in the difftest's positive-control build, where INCR adds 2.
void incr_command(Args args, Context& ctx) { add_to_integer(args[1], kPlantedBug ? 2 : 1, ctx); }

void decr_command(Args args, Context& ctx) { add_to_integer(args[1], -1, ctx); }

void incrby_command(Args args, Context& ctx) {
  const std::optional<std::int64_t> delta = parse_int64(args[2]);
  if (!delta) {
    resp::write_error(ctx.out, kErrNotInteger);
    return;
  }
  add_to_integer(args[1], *delta, ctx);
}

void decrby_command(Args args, Context& ctx) {
  const std::optional<std::int64_t> delta = parse_int64(args[2]);
  if (!delta) {
    resp::write_error(ctx.out, kErrNotInteger);
    return;
  }
  if (*delta == std::numeric_limits<std::int64_t>::min()) {
    resp::write_error(ctx.out, "ERR decrement would overflow");  // -(-2^63) is no int64
    return;
  }
  add_to_integer(args[1], -*delta, ctx);
}

// Appends to the value in place (keeping the TTL), or creates the key. A value never grows past
// the largest bulk string a client may send, 64 MiB; Redis applies its own limit,
// proto-max-bulk-len (512 MB), the same way.
void append_command(Args args, Context& ctx) {
  store::Value* const value = ctx.store.find(args[1], ctx.clock.now_ms());
  if (value == nullptr) {
    const store::Value& created =
        ctx.store.insert_or_assign(args[1], store::Value{.bytes = std::string(args[2])});
    resp::write_integer(ctx.out, static_cast<std::int64_t>(created.bytes.size()));
    return;
  }
  if (value->bytes.size() + args[2].size() > resp::kMaxBulkBytes) {
    resp::write_error(ctx.out, "ERR string exceeds maximum allowed size (proto-max-bulk-len)");
    return;
  }
  value->bytes.append(args[2]);
  resp::write_integer(ctx.out, static_cast<std::int64_t>(value->bytes.size()));
}

void strlen_command(Args args, Context& ctx) {
  const store::Value* const value = ctx.store.find(args[1], ctx.clock.now_ms());
  resp::write_integer(ctx.out,
                      value == nullptr ? 0 : static_cast<std::int64_t>(value->bytes.size()));
}

// Arity, flags and key positions as in Redis's command table.
constexpr auto kCommands = std::to_array<CommandSpec>({
    {.name = "get",
     .arity = 2,
     .flags = kReadonly,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = get_command},
    {.name = "set",
     .arity = -3,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = set_command},
    {.name = "mget",
     .arity = -2,
     .flags = kReadonly | kMultikey,
     .first_key = 1,
     .last_key = -1,
     .key_step = 1,
     .gather = Gather::kKeyOrder,
     .handler = mget_command},
    {.name = "mset",
     .arity = -3,
     .flags = kWrite | kMultikey,
     .first_key = 1,
     .last_key = -1,
     .key_step = 2,
     .gather = Gather::kOk,
     .handler = mset_command},
    {.name = "incr",
     .arity = 2,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = incr_command},
    {.name = "decr",
     .arity = 2,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = decr_command},
    {.name = "incrby",
     .arity = 3,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = incrby_command},
    {.name = "decrby",
     .arity = 3,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = decrby_command},
    {.name = "append",
     .arity = 3,
     .flags = kWrite,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = append_command},
    {.name = "strlen",
     .arity = 2,
     .flags = kReadonly,
     .first_key = 1,
     .last_key = 1,
     .key_step = 1,
     .handler = strlen_command},
});

}  // namespace

void add_string_commands(CommandTable& table) {
  for (const CommandSpec& spec : kCommands) {
    table.add(spec);
  }
}

}  // namespace coreshard::cmd
