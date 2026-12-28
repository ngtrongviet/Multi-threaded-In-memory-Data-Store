#include "server/shard.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "cmd/router.h"
#include "cmd/table.h"
#include "msg/messages.h"
#include "server/conn.h"

namespace coreshard::server {

void ShardKeyspace::check(std::string_view key) const noexcept {
  check_thread();
  assert(cmd::shard_of(key, shards_) == shard_ && "a key ran on a shard that doesn't own it");
  static_cast<void>(key);  // release builds check nothing
}

void ShardKeyspace::check_thread() const noexcept {
#ifndef NDEBUG
  if (owner_ == std::thread::id{}) {
    owner_ = std::this_thread::get_id();
  }
  assert(owner_ == std::this_thread::get_id() && "another thread touched a shard's keys");
#endif
}

ShardDispatcher::ShardDispatcher(cmd::ShardId self, msg::Mailbox& mailbox,
                                 const cmd::CommandTable& table, std::size_t overflow_limit)
    : self_(self),
      shards_(mailbox.shards()),
      mailbox_(mailbox),
      table_(table),
      keyspace_(self, mailbox.shards()),
      outbox_(self, mailbox, overflow_limit) {}

bool ShardDispatcher::command(Connection& conn, cmd::Args args, const Clock& clock, Buffer& out) {
  const cmd::CommandSpec* const spec = cmd::lookup(table_, args, out);
  if (spec == nullptr) {
    return false;  // unknown command or wrong argument count: the error is in `out`
  }
  if (cmd::concerns_whole_keyspace(*spec)) {
    if (shards_ == 1) {
      return cmd::run(*spec, args, keyspace_, clock, out);
    }
    broadcast(conn, *spec, args, clock);
    return false;
  }
  if (spec->first_key == 0) {
    return cmd::run(*spec, args, keyspace_, clock, out);  // no keys (PING, QUIT...): run here
  }
  if ((spec->flags & cmd::kMultikey) == 0) {
    const cmd::ShardId owner =
        cmd::shard_of(args[static_cast<std::size_t>(spec->first_key)], shards_);
    if (owner == self_) {
      return cmd::run(*spec, args, keyspace_, clock, out);
    }
    forward(conn, *spec, args, owner);
    return false;
  }
  if (!cmd::splits_into_units(*spec, args.size())) {
    // MSET with an unpaired key: its handler rejects the arguments before touching any key.
    return cmd::run(*spec, args, keyspace_, clock, out);
  }
  units_.clear();
  cmd::unit_shards(*spec, args, shards_, units_);
  const cmd::ShardId first = units_.front();
  if (std::ranges::all_of(units_, [first](cmd::ShardId shard) { return shard == first; })) {
    if (first == self_) {
      return cmd::run(*spec, args, keyspace_, clock, out);
    }
    forward(conn, *spec, args, first);
    return false;
  }
  scatter(conn, *spec, args, clock);
  return false;
}

void ShardDispatcher::forward(Connection& conn, const cmd::CommandSpec& spec, cmd::Args args,
                              cmd::ShardId owner) {
  const std::uint32_t slot = conn.open_slot(1, cmd::Gather::kNone, shards_, {});
  send_request(owner, {.conn_id = conn.id(), .slot = slot, .part = owner}, spec,
               std::vector<std::string>(args.begin(), args.end()));
}

void ShardDispatcher::broadcast(Connection& conn, const cmd::CommandSpec& spec, cmd::Args args,
                                const Clock& clock) {
  const std::uint32_t slot =
      conn.open_slot(static_cast<std::uint16_t>(shards_), spec.gather, shards_, {});
  for (std::size_t dst = 0; dst < shards_; ++dst) {
    if (dst != self_) {
      const auto shard = static_cast<cmd::ShardId>(dst);
      send_request(shard, {.conn_id = conn.id(), .slot = slot, .part = shard}, spec,
                   std::vector<std::string>(args.begin(), args.end()));
    }
  }
  part_.clear();
  cmd::run(spec, args, keyspace_, clock, part_);
  const std::span<const char> reply = part_.readable();
  conn.deliver({.conn_id = conn.id(), .slot = slot, .part = self_},
               std::string_view(reply.data(), reply.size()));
}

void ShardDispatcher::scatter(Connection& conn, const cmd::CommandSpec& spec, cmd::Args args,
                              const Clock& clock) {
  // Which shards take part: units_ names each one at least once.
  involved_.assign(shards_, 0);
  std::uint16_t parts = 0;
  for (const cmd::ShardId shard : units_) {
    if (involved_[shard] == 0) {
      involved_[shard] = 1;
      ++parts;
    }
  }
  const std::uint32_t slot = conn.open_slot(parts, spec.gather, shards_, units_);
  for (std::size_t dst = 0; dst < shards_; ++dst) {
    if (involved_[dst] == 0 || dst == self_) {
      continue;
    }
    const auto shard = static_cast<cmd::ShardId>(dst);
    std::vector<std::string> part_args;
    cmd::for_each_part_arg(spec, args, units_, shard,
                           [&part_args](std::string_view arg) { part_args.emplace_back(arg); });
    send_request(shard, {.conn_id = conn.id(), .slot = slot, .part = shard}, spec,
                 std::move(part_args));
  }
  if (involved_[self_] != 0) {
    argv_.clear();
    cmd::for_each_part_arg(spec, args, units_, self_,
                           [this](std::string_view arg) { argv_.push_back(arg); });
    part_.clear();
    cmd::run(spec, argv_, keyspace_, clock, part_);
    const std::span<const char> reply = part_.readable();
    conn.deliver({.conn_id = conn.id(), .slot = slot, .part = self_},
                 std::string_view(reply.data(), reply.size()));
  }
}

void ShardDispatcher::send_request(cmd::ShardId dst, const msg::ReplyAddress& to,
                                   const cmd::CommandSpec& spec, std::vector<std::string> args) {
  auto request = std::make_unique<msg::Request>();
  request->to = to;
  request->command = &spec;
  request->args = std::move(args);
  outbox_.send(dst, std::move(request));
}

void ShardDispatcher::end_iteration(ResponseSink& sink, const Clock& clock, bool inbox_ready) {
  if (inbox_ready || inbox_left_) {
    // Reset the eventfd before draining: a message pushed after this point re-arms it, so it
    // can't sit in a ring with nobody woken for it.
    mailbox_.clear(self_);
    inbox_left_ = false;
    for (std::size_t src = 0; src < shards_; ++src) {
      if (src == self_) {
        continue;
      }
      msg::Ring& ring = mailbox_.ring(src, self_);
      // At most one ring's worth per source per iteration, so a flood from one shard can't keep
      // this loop from its own sockets.
      std::size_t handled = 0;
      msg::Message message;
      while (handled < ring.capacity() && ring.try_pop(message)) {
        handle(message, static_cast<cmd::ShardId>(src), sink, clock);
        ++handled;
      }
      if (handled == ring.capacity()) {
        inbox_left_ = true;
      }
    }
  }
  outbox_.flush();  // this iteration's messages, and their destinations' wake-ups, once each
}

void ShardDispatcher::handle(msg::Message& message, cmd::ShardId from, ResponseSink& sink,
                             const Clock& clock) {
  if (auto* const request = std::get_if<std::unique_ptr<msg::Request>>(&message)) {
    const msg::Request& in = **request;
    argv_.assign(in.args.begin(), in.args.end());
    part_.clear();
    cmd::run(*in.command, argv_, keyspace_, clock, part_);  // checked by the origin: no lookup
    auto response = std::make_unique<msg::Response>();
    response->to = in.to;
    const std::span<const char> reply = part_.readable();
    response->reply.assign(reply.data(), reply.size());
    outbox_.send(from, std::move(response));
    return;
  }
  const msg::Response& in = *std::get<std::unique_ptr<msg::Response>>(message);
  sink.deliver(in.to, in.reply);
}

int ShardDispatcher::run_timers(std::int64_t now_ms, bool idle) {
  using std::chrono::steady_clock;
  store::Store& store = keyspace_.store();
  // This runs after every iteration: when nothing is due, it costs a look at the heap's top.
  bool expiry_left = false;
  if (const std::optional<std::int64_t> next = store.next_expiry_ms();
      next && store::expired(*next, now_ms)) {
    expiry_left = store.expire_due(now_ms, steady_clock::now() + kTimerBudget);
  }
  if (idle && store.rehashing()) {
    store.rehash_until(steady_clock::now() + kTimerBudget);
  }
  if (expiry_left || store.rehashing()) {
    return 0;
  }
  // Only this thread gives this shard's keys expiry times, and it calls this after every
  // iteration: with no deadline in the heap, nothing can fall due until something happens.
  const std::optional<std::int64_t> next = store.next_expiry_ms();
  return next ? sleep_until_due(*next - now_ms) : -1;
}

}  // namespace coreshard::server
