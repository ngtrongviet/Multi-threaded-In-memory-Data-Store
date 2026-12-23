// sn mode (spec M4): one shard per thread. Each shard owns one Store, and only its own thread ever
// touches it (invariant 1), so the data path takes no locks. A command for a key another shard
// owns travels to that shard as a Request and comes back as a Response with the reply ready.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "cmd/router.h"
#include "cmd/table.h"
#include "msg/mailbox.h"
#include "msg/messages.h"
#include "msg/outbox.h"
#include "server/dispatch.h"
#include "store/dict.h"
#include "store/keyspace.h"
#include "store/store.h"
#include "util/buffer.h"
#include "util/clock.h"

namespace coreshard::server {

// The keys of one shard. Debug builds check invariant 1 on every access: only the thread that
// first touched this keyspace touches it again, and only for keys its shard owns. A routing bug
// then fails at the faulty access, not as a wrong reply somewhere later, and an access from
// another thread, which would be a data race, fails the same way.
class ShardKeyspace final : public store::Keyspace {
 public:
  ShardKeyspace(cmd::ShardId shard, std::size_t shards) : shard_(shard), shards_(shards) {}

  [[nodiscard]] store::Entry* find(std::string_view key, std::int64_t now_ms) override {
    check(key);
    return store_.find(key, now_ms);
  }
  store::Entry& insert_or_assign(std::string_view key, std::string value,
                                 std::int64_t expire_at_ms) override {
    check(key);
    return store_.insert_or_assign(key, std::move(value), expire_at_ms);
  }
  void set_expiry(store::Entry& entry, std::int64_t expire_at_ms) override {
    check(entry.key());
    store_.set_expiry(entry, expire_at_ms);
  }
  bool erase(std::string_view key, std::int64_t now_ms) override {
    check(key);
    return store_.erase(key, now_ms);
  }
  [[nodiscard]] std::size_t size() const noexcept override {
    check_thread();
    return store_.size();
  }
  void clear() noexcept override {
    check_thread();
    store_.clear();
  }

  // The store itself, for the shard's timers: active expiry and idle rehash.
  [[nodiscard]] store::Store& store() noexcept {
    check_thread();
    return store_;
  }

 private:
  void check(std::string_view key) const noexcept;
  void check_thread() const noexcept;

  cmd::ShardId shard_;
  std::size_t shards_;
  store::Store store_;
#ifndef NDEBUG
  mutable std::thread::id owner_{};  // the first thread to touch the keys
#endif
};

// One shard's side of sn mode: routes its connections' commands, runs the Requests other shards
// send it, and passes their Responses to its event loop.
class ShardDispatcher final : public Dispatcher {
 public:
  // Shard `self` of mailbox.shards(). The table and the mailbox must outlive the dispatcher. The
  // shard stops reading its sockets while more than `overflow_limit` messages wait for one
  // destination's ring (spec: 10,000).
  ShardDispatcher(cmd::ShardId self, msg::Mailbox& mailbox, const cmd::CommandTable& table,
                  std::size_t overflow_limit);

  bool command(Connection& conn, cmd::Args args, const Clock& clock, Buffer& out) override;
  [[nodiscard]] int inbox_fd() const noexcept override { return mailbox_.wake_fd(self_); }
  void end_iteration(ResponseSink& sink, const Clock& clock, bool inbox_ready) override;
  [[nodiscard]] bool busy() const noexcept override { return outbox_.waiting() || inbox_left_; }
  [[nodiscard]] bool backlogged() const noexcept override { return outbox_.backlogged(); }
  int run_timers(std::int64_t now_ms, bool idle) override;

 private:
  // The command goes whole to `owner` (another shard); its reply comes back as one part.
  void forward(Connection& conn, const cmd::CommandSpec& spec, cmd::Args args, cmd::ShardId owner);
  // Every shard runs the whole command (DBSIZE, FLUSHALL); the replies are gathered.
  void broadcast(Connection& conn, const cmd::CommandSpec& spec, cmd::Args args,
                 const Clock& clock);
  // Each shard runs the units it owns (units_ says which); the replies are gathered.
  void scatter(Connection& conn, const cmd::CommandSpec& spec, cmd::Args args, const Clock& clock);
  void send_request(cmd::ShardId dst, const msg::ReplyAddress& to, const cmd::CommandSpec& spec,
                    std::vector<std::string> args);
  void handle(msg::Message& message, cmd::ShardId from, ResponseSink& sink, const Clock& clock);

  cmd::ShardId self_;
  std::size_t shards_;
  msg::Mailbox& mailbox_;
  const cmd::CommandTable& table_;
  ShardKeyspace keyspace_;
  msg::Outbox outbox_;
  bool inbox_left_ = false;  // the last drain stopped at its budget: drain again without a wake-up
  // Reused from command to command, so that the steady state doesn't allocate for them.
  std::vector<cmd::ShardId> units_;     // the shard of each unit of a multi-key command
  std::vector<char> involved_;          // by shard: does it run a part of the current command?
  std::vector<std::string_view> argv_;  // the arguments of a part or a Request, as views
  Buffer part_;                         // the reply of a part or a Request run here
};

}  // namespace coreshard::server
