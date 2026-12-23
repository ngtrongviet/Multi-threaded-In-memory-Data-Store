// How a connection's commands get executed: the one thing that differs between the two modes
// (spec M4 task 9). The parser, the command table, the handlers and the reply code are shared, so
// benchmarks of the two modes measure only how cores share data.
#pragma once

#include <string_view>

#include "cmd/table.h"
#include "msg/messages.h"
#include "store/striped_store.h"
#include "util/buffer.h"
#include "util/clock.h"

namespace coreshard::server {

class Connection;

// Where an event loop takes the Responses that other shards send it (sn mode). The loop finds the
// connection by id and completes its reply slot, or drops the Response if the connection has
// closed meanwhile (invariant 4).
class ResponseSink {
 public:
  virtual void deliver(const msg::ReplyAddress& to, std::string_view reply) = 0;

 protected:
  ResponseSink() = default;
  ResponseSink(const ResponseSink&) = default;
  ResponseSink& operator=(const ResponseSink&) = default;
  ResponseSink(ResponseSink&&) = default;
  ResponseSink& operator=(ResponseSink&&) = default;
  ~ResponseSink() = default;  // never deleted through this interface
};

// One per event loop. The loop calls command() for each parsed command, and the other members once
// per iteration; all on the loop's own thread.
class Dispatcher {
 public:
  Dispatcher() = default;
  Dispatcher(const Dispatcher&) = delete;
  Dispatcher& operator=(const Dispatcher&) = delete;
  Dispatcher(Dispatcher&&) = delete;
  Dispatcher& operator=(Dispatcher&&) = delete;
  virtual ~Dispatcher() = default;  // the server owns its dispatchers through this type

  // Runs or forwards one parsed command of `conn`; `args` is not empty and stays valid only during
  // the call. A reply known now is appended to `out`. A command that other shards must answer
  // opens a reply slot on `conn` instead and leaves `out` alone. Returns true if the connection
  // must close after this reply (QUIT).
  virtual bool command(Connection& conn, cmd::Args args, const Clock& clock, Buffer& out) = 0;

  // The rest is for sn mode; locked mode keeps these defaults.

  // A descriptor for the loop's epoll set, readable when other shards have sent messages; or -1.
  [[nodiscard]] virtual int inbox_fd() const noexcept { return -1; }

  // Called once per loop iteration, after the socket events: handles the messages other shards
  // sent, if `inbox_ready` or if some were left over last time, then sends this iteration's
  // messages and wakes their destinations (spec §3, "One event-loop iteration", steps 3 and 4).
  virtual void end_iteration(ResponseSink& /*sink*/, const Clock& /*clock*/, bool /*inbox_ready*/) {
  }

  // True if the loop must poll rather than sleep: messages wait for room in a full ring, or
  // arrived faster than one iteration handles.
  [[nodiscard]] virtual bool busy() const noexcept { return false; }

  // True while the loop must stop reading its sockets, so that TCP slows the clients down
  // (back-pressure, invariant 5).
  [[nodiscard]] virtual bool backlogged() const noexcept { return false; }
};

// Locked mode (spec M3): every command runs at once on the store all threads share, holding the
// locks of the stripes its keys are in. Replies are always ready at once, so no slot is opened.
class LockedDispatcher final : public Dispatcher {
 public:
  LockedDispatcher(const cmd::CommandTable& table, store::StripedStore& store)
      : table_(table), store_(store) {}

  bool command(Connection& /*conn*/, cmd::Args args, const Clock& clock, Buffer& out) override {
    return cmd::execute(table_, args, store_, clock, out);
  }

 private:
  const cmd::CommandTable& table_;
  store::StripedStore& store_;
};

}  // namespace coreshard::server
