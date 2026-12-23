#include "cmd/table.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

#include "resp/writer.h"
#include "store/striped_store.h"
#include "util/ascii.h"
#include "util/buffer.h"
#include "util/clock.h"

namespace coreshard::cmd {
namespace {

// How much of a client's text Redis repeats in "unknown command" and "unknown subcommand" errors.
constexpr std::size_t kMaxEcho = 128;

// The rules every spec must follow, so that M3 and M4 can act on the metadata alone, without
// knowing what any handler does.
void check(const CommandSpec& spec) {
  const auto fail = [&spec](std::string_view problem) {
    throw std::invalid_argument("coreshard::cmd: command '" + std::string(spec.name) +
                                "': " + std::string(problem));
  };
  if (spec.name.empty() ||
      !std::ranges::all_of(spec.name, [](char c) { return c >= 'a' && c <= 'z'; })) {
    fail("the name must be lower-case letters");
  }
  if (spec.arity == 0) {
    fail("arity 0 means nothing; use n for exactly n arguments or -n for at least n");
  }
  if (spec.handler == nullptr) {
    fail("no handler");
  }
  const Flags kind = spec.flags & (kWrite | kReadonly | kAdmin);
  if ((kind != kWrite && kind != kReadonly && kind != kAdmin) ||
      (spec.flags & ~(kWrite | kReadonly | kMultikey | kAdmin)) != 0) {
    fail("the flags need exactly one of kWrite, kReadonly and kAdmin, plus kMultikey at most");
  }
  // M4 splits exactly these commands across shards, so exactly these must say how to gather.
  const bool spans_shards = (spec.flags & kMultikey) != 0 || concerns_whole_keyspace(spec);
  if ((spec.gather != Gather::kNone) != spans_shards) {
    fail("a gather is needed exactly by kMultikey commands and keyless reads or writes");
  }
  if (spec.gather == Gather::kKeyOrder && spec.key_step != 1) {
    fail("kKeyOrder reassembles one value per key, so its keys must be consecutive");
  }
  if (spec.first_key == 0) {
    if (spec.last_key != 0 || spec.key_step != 0 || (spec.flags & kMultikey) != 0) {
      fail("a command without keys has no key positions and isn't kMultikey");
    }
    return;
  }
  if (spec.first_key < 0 || spec.key_step <= 0 || spec.last_key == 0 ||
      (spec.last_key > 0 && spec.last_key < spec.first_key)) {
    fail("the key positions are out of order");
  }
  if (std::max(spec.first_key, spec.last_key) >= std::abs(spec.arity)) {
    fail("a key position lies beyond the arguments the arity guarantees");
  }
  if (kind == kAdmin) {
    fail("kAdmin commands take no keys");
  }
  if (((spec.flags & kMultikey) != 0) != (spec.last_key != spec.first_key)) {
    fail("kMultikey must be set exactly when a call can name more than one key");
  }
  if ((spec.flags & kMultikey) != 0 && spec.last_key != -1) {
    fail(
        "a kMultikey command's keys run to the last argument (last_key -1), so sn mode can split "
        "it into whole units of key_step arguments");
  }
}

// "ERR unknown command 'foo', with args beginning with: 'a' 'b' ". Like Redis, it repeats the
// name as sent, then, if there are arguments, quotes them while fewer than 128 bytes of them have
// been listed, cutting the last one short to fit.
void reply_unknown_command(Buffer& out, Args args) {
  std::string message = "ERR unknown command '";
  message += args.front().substr(0, kMaxEcho);
  message += '\'';
  if (args.size() >= 2) {
    message += ", with args beginning with: ";
  }
  const std::size_t start = message.size();
  for (const std::string_view arg : args.subspan(1)) {
    const std::size_t listed = message.size() - start;
    if (listed >= kMaxEcho) {
      break;
    }
    message += '\'';
    message += arg.substr(0, kMaxEcho - listed);
    message += "' ";
  }
  resp::write_error(out, message);
}

}  // namespace

void CommandTable::add(const CommandSpec& spec) {
  check(spec);
  if (!commands_.emplace(spec.name, spec).second) {
    throw std::invalid_argument("coreshard::cmd: command '" + std::string(spec.name) +
                                "' is registered twice");
  }
  longest_name_ = std::max(longest_name_, spec.name.size());
}

const CommandSpec* CommandTable::find(std::string_view name) const {
  if (name.size() > longest_name_) {
    return nullptr;  // e.g. a 64 KiB inline line of garbage costs one comparison
  }
  const auto it = commands_.find(name);
  return it == commands_.end() ? nullptr : &it->second;
}

CommandTable make_command_table() {
  CommandTable table;
  add_string_commands(table);
  add_key_commands(table);
  add_admin_commands(table);
  return table;
}

const CommandSpec* lookup(const CommandTable& table, Args args, Buffer& out) {
  assert(!args.empty());
  const CommandSpec* const spec = table.find(args.front());
  if (spec == nullptr) {
    reply_unknown_command(out, args);
    return nullptr;
  }
  if (!arity_matches(*spec, args.size())) {
    reply_wrong_arity(out, spec->name);
    return nullptr;
  }
  return spec;
}

bool run(const CommandSpec& spec, Args args, store::Keyspace& store, const Clock& clock,
         Buffer& out) {
  Context ctx{.store = store, .clock = clock, .out = out};
  spec.handler(args, ctx);
  return ctx.close_after_reply;
}

bool execute(const CommandTable& table, Args args, store::StripedStore& store, const Clock& clock,
             Buffer& out) {
  const CommandSpec* const spec = lookup(table, args, out);
  if (spec == nullptr) {
    return false;
  }
  // The key positions say which stripes to lock (spec M3 task 4). A multi-key command such as
  // MSET holds all of its stripes while it runs, so in locked mode it is atomic.
  store::StripedStore::Guard keys(store);
  if (concerns_whole_keyspace(*spec)) {
    keys.lock_all();
  } else {
    for_each_key_index(*spec, args.size(), [&](std::size_t i) { keys.add(args[i]); });
    keys.lock();
  }
  return run(*spec, args, keys, clock, out);
}

void reply_wrong_arity(Buffer& out, std::string_view command) {
  std::string message = "ERR wrong number of arguments for '";
  message += command;
  message += "' command";
  resp::write_error(out, message);
}

void reply_invalid_expire_time(Buffer& out, std::string_view command) {
  std::string message = "ERR invalid expire time in '";
  message += command;
  message += "' command";
  resp::write_error(out, message);
}

void reply_unknown_subcommand(Buffer& out, Args args) {
  assert(args.size() >= 2);
  std::string message = "ERR unknown subcommand '";
  message += args[1].substr(0, kMaxEcho);
  message += "'. Try ";
  std::ranges::transform(args[0], std::back_inserter(message), to_upper_ascii);
  message += " HELP.";
  resp::write_error(out, message);
}

}  // namespace coreshard::cmd
