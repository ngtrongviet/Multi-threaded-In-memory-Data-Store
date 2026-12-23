// The command table (spec M1 task 5): maps each command name to its handler and to what callers
// must know before running it — arity, flags and key positions.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <unordered_map>

#include "store/keyspace.h"
#include "util/ascii.h"
#include "util/buffer.h"
#include "util/clock.h"

namespace coreshard::store {
class StripedStore;
}  // namespace coreshard::store

namespace coreshard::cmd {

// What a handler may touch while it runs one command.
struct Context {
  store::Keyspace& store;          // the keys this command may touch, already locked for it
  const Clock& clock;              // handlers read now_ms() once and use that instant throughout
  Buffer& out;                     // the reply goes here
  bool close_after_reply = false;  // set by QUIT: send what is buffered, then close
};

// A command's arguments. args[0] is the command name as the client sent it, so a key's position
// is its index here, as in Redis.
using Args = std::span<const std::string_view>;

// Runs one command whose name and argument count have been checked, and appends exactly one
// reply to ctx.out. Handlers keep no state of their own, so a plain function pointer suffices.
using Handler = void (*)(Args args, Context& ctx);

// What a command touches, combined with |. Every command has exactly one of kWrite, kReadonly
// and kAdmin; kMultikey may be added. M3 locks by them and M4 routes by them. A command that takes
// no key yet reads or writes (DBSIZE, FLUSHALL) concerns the whole keyspace.
using Flags = std::uint32_t;
inline constexpr Flags kWrite = 1U << 0;     // may change the keyspace
inline constexpr Flags kReadonly = 1U << 1;  // reads the keyspace and never changes it
inline constexpr Flags kMultikey = 1U << 2;  // may name several keys, which M4 splits by shard
inline constexpr Flags kAdmin = 1U << 3;     // concerns the connection or the server, never keys

// How the replies of a command that sn mode splits across shards combine into the client's one
// reply (spec M4 task 4). Only a command that can touch keys on several shards has one: a
// kMultikey command, or one that concerns the whole keyspace. Every other command runs whole on
// one shard and its reply passes through.
enum class Gather : std::uint8_t {
  kNone,      // never split
  kKeyOrder,  // MGET: every part's values, put back in the order the keys were given
  kSum,       // DEL, EXISTS, DBSIZE: the sum of the parts' integers
  kOk,        // MSET, FLUSHALL: +OK once every part has acknowledged
};

// One command. Arity and key positions follow Redis's command table.
struct CommandSpec {
  std::string_view name{};  // lower case, e.g. "get". Must outlive the table: use a literal
  int arity = 0;            // n > 0: exactly n arguments, name included; n < 0: at least -n
  Flags flags = 0;
  int first_key = 0;  // index of the first key; 0 for commands that take no key
  int last_key = 0;   // index of the last key; a negative value counts from the end (-1 = last)
  int key_step = 0;   // distance between keys: 1 in DEL k1 k2, 2 in MSET k1 v1 k2 v2
  Gather gather = Gather::kNone;
  Handler handler = nullptr;
};

// True for a command that reads or writes the keyspace without naming a key (DBSIZE, FLUSHALL):
// it concerns every key, so M3 locks every stripe for it and M4 sends it to every shard.
[[nodiscard]] constexpr bool concerns_whole_keyspace(const CommandSpec& spec) noexcept {
  return (spec.flags & (kWrite | kReadonly)) != 0 && spec.first_key == 0;
}

// True if a call with `argc` arguments, the name included, satisfies spec.arity.
[[nodiscard]] constexpr bool arity_matches(const CommandSpec& spec, std::size_t argc) noexcept {
  if (spec.arity >= 0) {
    return argc == static_cast<std::size_t>(spec.arity);
  }
  return argc >= static_cast<std::size_t>(-static_cast<std::int64_t>(spec.arity));
}

// Calls visit(i) for every index i of a call's arguments that holds a key: first_key, then each
// key_step-th index up to last_key. Commands without keys visit nothing. `argc` is the call's
// argument count and must have passed arity_matches(). M3 locks and M4 routes by these indexes.
template <typename Visit>
void for_each_key_index(const CommandSpec& spec, std::size_t argc, Visit visit) {
  if (spec.first_key <= 0 || spec.last_key == 0 || spec.key_step <= 0) {
    return;
  }
  std::size_t end = argc;  // one past the last key
  if (spec.last_key > 0) {
    end = std::min(end, static_cast<std::size_t>(spec.last_key) + 1);
  } else {
    const auto from_end = static_cast<std::size_t>(-static_cast<std::int64_t>(spec.last_key));
    end = argc >= from_end ? argc - from_end + 1 : 0;
  }
  for (auto i = static_cast<std::size_t>(spec.first_key); i < end;
       i += static_cast<std::size_t>(spec.key_step)) {
    visit(i);
  }
}

// Name → CommandSpec, with names matched in any letter case. Built once at startup and only read
// afterwards, so M3's threads can share one table without locks.
class CommandTable {
 public:
  // Throws std::invalid_argument if the spec is inconsistent (see table.cpp) or its name is taken.
  // Either is a bug in a registration function; the unit tests build the full table, so they
  // catch it before any server does.
  void add(const CommandSpec& spec);

  // The command called `name` in any letter case, or nullptr if there is none.
  [[nodiscard]] const CommandSpec* find(std::string_view name) const;

  [[nodiscard]] std::size_t size() const noexcept { return commands_.size(); }

 private:
  // Hash and equality must agree: names equal apart from case must hash alike, so the hash folds
  // case exactly as the comparison does. FNV-1a: short keys, no seed needed.
  struct NameHash {
    std::size_t operator()(std::string_view name) const noexcept {
      std::uint64_t hash = 14695981039346656037ULL;
      for (const char c : name) {
        hash ^= static_cast<unsigned char>(to_lower_ascii(c));
        hash *= 1099511628211ULL;
      }
      return static_cast<std::size_t>(hash);
    }
  };
  struct NameEqual {
    bool operator()(std::string_view lhs, std::string_view rhs) const noexcept {
      return equals_ignore_case(lhs, rhs);
    }
  };

  // The keys are the specs' own names, which point to literals: no copies.
  std::unordered_map<std::string_view, CommandSpec, NameHash, NameEqual> commands_;
  std::size_t longest_name_ = 0;  // a longer name can't match, so find() skips hashing it
};

// Every command in the spec's scope. Explicit calls, not self-registering globals: a static
// library contributes an object file to a program only if something references it, so a handler
// file that only registers itself from a global constructor would silently drop out of the link.
[[nodiscard]] CommandTable make_command_table();
void add_string_commands(CommandTable& table);  // strings.cpp
void add_key_commands(CommandTable& table);     // keys.cpp
void add_admin_commands(CommandTable& table);   // admin.cpp

// Finds the command `args` names and checks its argument count. On failure it appends Redis's
// error reply ("unknown command", "wrong number of arguments") to `out` and returns nullptr.
// `args` must not be empty.
[[nodiscard]] const CommandSpec* lookup(const CommandTable& table, Args args, Buffer& out);

// Runs a command that lookup() accepted, on `store`, and returns true if it asked for the
// connection to close after this reply (QUIT). Nothing is locked: the caller makes sure no other
// thread can touch the keys meanwhile (sn mode: `store` is the running shard's own).
bool run(const CommandSpec& spec, Args args, store::Keyspace& store, const Clock& clock,
         Buffer& out);

// Runs one parsed command against the keyspace that every thread shares (locked mode, spec M3):
// finds it by name, checks its argument count, locks the stripes its keys are in (every stripe if
// it concerns the whole keyspace, none if it takes no key), calls its handler, unlocks. An unknown
// name or a wrong count gets Redis's error reply instead, with no lock taken. `args` must not be
// empty: the connection skips commands without arguments, as Redis does. Returns true if the
// command asked for the connection to close after this reply (QUIT).
bool execute(const CommandTable& table, Args args, store::StripedStore& store, const Clock& clock,
             Buffer& out);

// Error replies that several command files share, worded as Redis words them. M2's difftest
// compares only an error's first word, but clients and people read the rest.
inline constexpr std::string_view kErrNotInteger = "ERR value is not an integer or out of range";
inline constexpr std::string_view kErrSyntax = "ERR syntax error";

// "ERR wrong number of arguments for 'get' command". `command` is the lower-case name Redis
// reports, such as "get" or "config|get" for a subcommand.
void reply_wrong_arity(Buffer& out, std::string_view command);

// "ERR invalid expire time in 'set' command".
void reply_invalid_expire_time(Buffer& out, std::string_view command);

// "ERR unknown subcommand 'x'. Try CONFIG HELP.", for args = {"config", "x", ...}.
void reply_unknown_subcommand(Buffer& out, Args args);

}  // namespace coreshard::cmd
