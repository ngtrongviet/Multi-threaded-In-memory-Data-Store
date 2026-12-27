#include "server/conn.h"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "cmd/router.h"
#include "cmd/table.h"
#include "resp/parser.h"
#include "resp/writer.h"
#include "server/dispatch.h"

namespace coreshard::server {
namespace {

// recv() size (spec M1 task 3).
constexpr std::size_t kReadChunk = std::size_t{64} << 10;

}  // namespace

Connection::Connection(UniqueFd socket, std::uint64_t id, CommandEnv env, ConnectionLimits limits)
    : socket_(std::move(socket)), id_(id), env_(env), limits_(limits) {}

void Connection::on_events(std::uint32_t events, bool may_read) {
  // EPOLLHUP and EPOLLERR need no branch of their own: the recv() or send() below returns 0 or
  // the error, and the normal paths deal with it.
  if (may_read && reading_ && (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0) {
    read_and_execute();
  }
  // Send right away rather than waiting for EPOLLOUT: usually the socket has room, and the
  // replies leave in this same iteration.
  if (!finished() && !out_.empty()) {
    flush();
  }
}

std::uint32_t Connection::interest() const noexcept {
  if (finished()) {
    return 0;
  }
  std::uint32_t events = 0;
  if (reading_) {
    events |= EPOLLIN;
  }
  if (!out_.empty()) {
    events |= EPOLLOUT;
  }
  return events;
}

bool Connection::finished() const noexcept {
  switch (close_reason_) {
    case CloseReason::kNone:
      return false;
    case CloseReason::kClientClosed:
    case CloseReason::kQuit:
    case CloseReason::kProtocolError:
      return out_.empty() && slots_.empty();
    case CloseReason::kOutputLimit:
    case CloseReason::kInputLimit:
    case CloseReason::kIoError:
      return true;
  }
  return true;
}

// recv() in 64 KiB chunks until EAGAIN (spec M1 task 3), up to the read budget. Commands run
// after every chunk, so the input buffer only ever holds the one command still arriving.
void Connection::read_and_execute() {
  std::size_t budget = limits_.read_budget_bytes;
  while (reading_ && budget > 0) {
    const std::span<char> room = in_.prepare(kReadChunk);
    const ssize_t n = ::recv(socket_.get(), room.data(), kReadChunk, 0);
    if (n > 0) {
      const auto received = static_cast<std::size_t>(n);
      in_.commit(received);
      budget -= std::min(budget, received);
      execute_complete_commands();
      if (reading_ && in_.size() > limits_.max_input_bytes) {
        close_now(CloseReason::kInputLimit);
      }
      if (limits_.stop_at_short_read && received < kReadChunk) {
        return;  // the receive queue was empty: see ConnectionLimits
      }
    } else if (n == 0) {
      stop_reading(CloseReason::kClientClosed);
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return;  // drained: epoll reports the socket again when more arrives
    } else if (errno != EINTR) {
      close_now(CloseReason::kIoError);
    }
  }
}

void Connection::execute_complete_commands() {
  while (reading_) {
    // The output cap: before adding another reply, give a reading client the chance to drain
    // what is queued. If that doesn't bring the output under the cap, the client isn't reading.
    if (out_.size() >= limits_.max_output_bytes) {
      flush();
      if (!reading_) {
        return;  // the send failed: the connection is already closing
      }
      if (out_.size() >= limits_.max_output_bytes) {
        close_now(CloseReason::kOutputLimit);
        return;
      }
    }
    std::size_t consumed = 0;
    const resp::ParseStatus status = parser_.parse(in_.readable(), command_, consumed);
    if (status == resp::ParseStatus::NeedMore) {
      return;
    }
    if (status == resp::ParseStatus::Error) {
      resp::write_error(reply_buffer(), command_.error);
      commit_reply();
      stop_reading(CloseReason::kProtocolError);  // reply, then close, as Redis does
      return;
    }
    // command_.args are views into in_, so the command runs before its bytes are consumed.
    // A frame without arguments ("*0", a blank line) gets no reply, as in Redis.
    bool quit = false;
    if (!command_.args.empty()) {
      quit = env_.dispatcher.command(*this, command_.args, env_.clock, reply_buffer());
      if (!reading_) {
        return;  // a reply completed by this command hit the output cap: in_ is already gone
      }
      commit_reply();
    }
    in_.consume(consumed);
    if (quit) {
      stop_reading(CloseReason::kQuit);  // whatever the client sent after QUIT never runs
      return;
    }
  }
}

// send() until the socket would block or the replies are all gone. MSG_NOSIGNAL turns writing to
// a closed connection into an EPIPE error instead of a SIGPIPE that would kill the server.
void Connection::flush() {
  while (!out_.empty()) {
    const std::span<const char> pending = out_.readable();
    const ssize_t n = ::send(socket_.get(), pending.data(), pending.size(), MSG_NOSIGNAL);
    if (n > 0) {
      out_.consume(static_cast<std::size_t>(n));
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      return;  // the kernel's send buffer is full: EPOLLOUT reports when there is room again
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      close_now(CloseReason::kIoError);  // EPIPE, ECONNRESET...: the client is gone
      return;
    }
  }
}

std::uint32_t Connection::open_slot(std::uint16_t parts, cmd::Gather gather, std::size_t shards,
                                    std::span<const cmd::ShardId> units) {
  assert(parts > 0 && later_.empty());
  ReplySlot& slot = slots_.emplace_back();
  slot.id = next_slot_++;
  slot.missing = parts;
  slot.gather = gather;
  if (gather != cmd::Gather::kNone) {
    slot.parts.resize(shards);
    slot.units.assign(units.begin(), units.end());
  }
  return slot.id;
}

void Connection::deliver(const msg::ReplyAddress& to, std::string_view reply) {
  assert(to.conn_id == id_);
  if (slots_.empty()) {
    return;
  }
  const std::uint32_t index = to.slot - slots_.front().id;  // wraps around as the ids do
  if (index >= slots_.size() || slots_[index].missing == 0) {
    return;
  }
  ReplySlot& waiting = slots_[index];
  if (waiting.gather == cmd::Gather::kNone) {
    waiting.reply.assign(reply);
  } else {
    assert(to.part < waiting.parts.size() && waiting.parts[to.part].empty());
    waiting.parts[to.part].assign(reply);
  }
  if (--waiting.missing == 0 && waiting.gather != cmd::Gather::kNone) {
    cmd::gather(waiting.gather, waiting.parts, waiting.units, waiting.reply);
    waiting.parts = {};  // free the parts now, not when the slot leaves
    waiting.units = {};
  }
  release_ready_slots();
}

void Connection::commit_reply() {
  if (later_.empty()) {
    return;
  }
  ReplySlot& slot = slots_.emplace_back();
  slot.id = next_slot_++;
  const std::span<const char> bytes = later_.readable();
  slot.reply.assign(bytes.data(), bytes.size());
  later_.clear();
}

void Connection::release_ready_slots() {
  while (!slots_.empty() && slots_.front().missing == 0) {
    // The output cap, as in execute_complete_commands(): replies from other shards reach the
    // output here, so a client that has stopped reading must be caught here too. Before adding
    // another reply, let a reading client drain what is queued; if that doesn't bring the output
    // under the cap, the client isn't reading.
    if (out_.size() >= limits_.max_output_bytes) {
      flush();
      if (out_.size() >= limits_.max_output_bytes && !finished()) {
        close_now(CloseReason::kOutputLimit);
      }
      if (finished()) {
        return;  // closed, by the cap or by a failed send: slots_ is gone
      }
    }
    out_.append(slots_.front().reply);
    slots_.pop_front();
  }
}

void Connection::stop_reading(CloseReason reason) {
  reading_ = false;
  close_reason_ = reason;
  in_.clear();
}

void Connection::close_now(CloseReason reason) {
  stop_reading(reason);
  out_.clear();
  later_.clear();
  slots_.clear();  // replies still on their way are dropped when they arrive (invariant 4)
}

}  // namespace coreshard::server
