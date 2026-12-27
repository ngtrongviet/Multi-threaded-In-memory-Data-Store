// One client connection (spec M1 task 3): its socket, an id that is never reused, the bytes
// received but not yet executed, the replies not yet sent, and the parser's state. In sn mode it
// also holds the replies that other shards have yet to send, so that every reply still leaves in
// request order (spec M4 task 5).
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "cmd/router.h"
#include "cmd/table.h"
#include "msg/messages.h"
#include "resp/parser.h"
#include "util/buffer.h"
#include "util/clock.h"
#include "util/fd.h"

namespace coreshard::server {

class Dispatcher;

// What a connection needs to run commands: its event loop's dispatcher, which decides where a
// command runs, and the loop's clock.
struct CommandEnv {
  Dispatcher& dispatcher;
  const Clock& clock;  // the loop's own: read once per iteration
};

// Bounds on what one client can make the server hold or do.
struct ConnectionLimits {
  // A client that stops reading its replies is closed once this much output is waiting
  // (spec §7: "cap the output buffer at 64 MB, then close the connection").
  std::size_t max_output_bytes = std::size_t{64} << 20;
  // An unfinished command may not buffer more than this. The parser limits each argument, not
  // their total: without this, one command could announce 1,048,576 arguments of 64 MiB each.
  // 1 GiB is also Redis's default client-query-buffer-limit.
  std::size_t max_input_bytes = std::size_t{1} << 30;
  // Bytes read per readiness event. One client streaming at full speed would otherwise keep the
  // loop reading its socket forever, starving every other client and the shutdown signal.
  // Level-triggered epoll reports the unread rest on the next iteration, so nothing is lost.
  std::size_t read_budget_bytes = std::size_t{1} << 20;
  // --stop-at-short-read (M7, docs/OPTIMISATIONS.md): a recv that returns less than it asked for
  // emptied the socket, so skip the next one, which would only say EAGAIN. Level-triggered epoll
  // reports the socket again if more arrived in between.
  bool stop_at_short_read = false;
};

// Why a connection finished. The first three let the replies already due reach the client,
// including those still waiting for other shards.
enum class CloseReason : std::uint8_t {
  kNone,           // still open
  kClientClosed,   // the client shut down its sending side (recv() returned 0)
  kQuit,           // the client sent QUIT
  kProtocolError,  // the input broke RESP; the reply is "-ERR Protocol error: ..."
  kOutputLimit,    // the client stopped reading its replies: closed at once
  kInputLimit,     // an unfinished command grew past max_input_bytes: closed at once
  kIoError,        // recv() or send() failed, e.g. the client reset the connection
};

class Connection {
 public:
  // `socket` must be non-blocking. `env` must outlive the connection.
  Connection(UniqueFd socket, std::uint64_t id, CommandEnv env, ConnectionLimits limits = {});

  // A connection has an identity: the event loop finds it by id and never moves it.
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  Connection(Connection&&) = delete;
  Connection& operator=(Connection&&) = delete;
  ~Connection() = default;

  // Handles what epoll reported for the socket (EPOLLIN, EPOLLOUT, EPOLLHUP, EPOLLERR): reads,
  // runs every complete command in order, appends their replies, then sends until the socket
  // would block. Pipelining needs nothing more: one read can hold many commands. With `may_read`
  // false (back-pressure) it reads nothing and only sends.
  void on_events(std::uint32_t events, bool may_read = true);

  // The epoll events to watch next: EPOLLIN while the connection accepts input, plus EPOLLOUT
  // only while replies wait to be sent. 0 once finished().
  [[nodiscard]] std::uint32_t interest() const noexcept;

  // True once the connection should be closed: at once for a limit or an I/O error, otherwise
  // after the last reply has been sent.
  [[nodiscard]] bool finished() const noexcept;

  [[nodiscard]] CloseReason close_reason() const noexcept { return close_reason_; }
  [[nodiscard]] std::uint64_t id() const noexcept { return id_; }
  [[nodiscard]] int fd() const noexcept { return socket_.get(); }

  // For a dispatcher, during command(): this command's reply will come from other shards. Opens a
  // reply slot that waits for `parts` parts and returns its number, which the Requests carry.
  // `gather` says how the parts combine (kNone: one part, passed through); `shards` is the shard
  // count, as parts are numbered by shard; `units` is the shard of each key (kKeyOrder only).
  // Replies leave in slot order: one that is ready waits behind every slot opened before it.
  std::uint32_t open_slot(std::uint16_t parts, cmd::Gather gather, std::size_t shards,
                          std::span<const cmd::ShardId> units);

  // A part of one of this connection's slots has arrived (`to` names the slot and the part).
  // When the slot is complete, it and every ready slot after it move to the output; the event
  // loop then sends them. A slot this connection doesn't have is ignored: it was dropped when the
  // connection closed abruptly.
  void deliver(const msg::ReplyAddress& to, std::string_view reply);

  // Commands whose replies are not yet in the output: waiting for other shards, or behind one
  // that is.
  [[nodiscard]] std::size_t pending_slots() const noexcept { return slots_.size(); }

 private:
  // One command's reply, in request order (spec M4 task 5).
  struct ReplySlot {
    std::uint32_t id = 0;       // consecutive: slot ids - slots_.front().id is the deque index
    std::uint16_t missing = 0;  // parts still to arrive; 0 once the reply is ready
    cmd::Gather gather = cmd::Gather::kNone;
    std::string reply{};                // the client's reply, once ready
    std::vector<std::string> parts{};   // a gather's replies by shard, until complete
    std::vector<cmd::ShardId> units{};  // kKeyOrder: the shard of each key
  };

  void read_and_execute();
  void execute_complete_commands();
  // Where a reply known now goes: straight into out_ when nothing earlier is pending, otherwise
  // into later_, which commit_reply() then turns into a ready slot.
  Buffer& reply_buffer() noexcept { return slots_.empty() ? out_ : later_; }
  void commit_reply();
  void release_ready_slots();  // moves the ready slots at the head into out_
  void flush();
  void stop_reading(CloseReason reason);  // graceful: what is queued is still sent
  void close_now(CloseReason reason);     // abrupt: what is queued is dropped

  UniqueFd socket_;
  std::uint64_t id_;
  CommandEnv env_;
  ConnectionLimits limits_;
  Buffer in_;     // received, not yet executed: at most one unfinished command after each read
  Buffer out_;    // replies not yet sent
  Buffer later_;  // a reply known now that must wait for earlier slots (see reply_buffer())
  std::deque<ReplySlot> slots_;  // always empty in locked mode
  std::uint32_t next_slot_ = 0;
  resp::Parser parser_;
  resp::Command command_;  // reused, so its vector of arguments stops allocating once warm
  bool reading_ = true;
  CloseReason close_reason_ = CloseReason::kNone;
};

}  // namespace coreshard::server
