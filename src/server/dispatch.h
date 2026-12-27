// How a connection's commands get executed: the one thing that differs between the two modes
// (spec M4 task 9). The parser, the command table, the handlers and the reply code are shared, so
// benchmarks of the two modes measure only how cores share data.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string_view>

#include "cmd/table.h"
#include "msg/messages.h"
#include "store/striped_store.h"
#include "util/buffer.h"
#include "util/clock.h"

namespace coreshard::server {

// Timers (spec M5 tasks 3 and 6; §3, step 6): each kind of work, active expiry and the idle
// rehash, gets this much time per loop iteration.
inline constexpr std::chrono::milliseconds kTimerBudget{1};

// The longest a loop with deadlines ahead sleeps before it looks again: bounds the delay after a
// jump of the wall clock, and in locked mode after another thread gave a key in this thread's
// share an expiry time. Redis's active expiry runs every 100 ms too (hz 10).
inline constexpr int kMaxTimerSleepMs = 100;

// epoll_wait's timeout for a deadline `ms_left` milliseconds from now (0 or less once it has
// passed): until it is due, at most kMaxTimerSleepMs. A key is alive at its expiry time and gone
// 1 ms later (store::expired), so the loop wakes 1 ms after it.
[[nodiscard]] inline int sleep_until_due(std::int64_t ms_left) noexcept {
  if (ms_left >= kMaxTimerSleepMs) {
    return kMaxTimerSleepMs;
  }
  return static_cast<int>(std::max<std::int64_t>(ms_left + 1, 0));
}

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
  // Wake-up suppression (M7, msg/mailbox.h): before the loop blocks in epoll_wait, and after it
  // returns. prepare_to_sleep() returning false means a message has arrived: don't block.
  [[nodiscard]] virtual bool prepare_to_sleep() noexcept { return true; }
  virtual void woke_up() noexcept {}

  // True while the loop must stop reading its sockets, so that TCP slows the clients down
  // (back-pressure, invariant 5).
  [[nodiscard]] virtual bool backlogged() const noexcept { return false; }

  // Both modes. Called once per loop iteration, after the replies have gone out, with the
  // iteration's time: active expiry, and when the iteration had nothing to do (`idle`),
  // incremental rehash; each within kTimerBudget. Returns how long the loop may then sleep, as
  // epoll_wait's timeout: 0 if work is left, -1 if nothing is due ever.
  virtual int run_timers(std::int64_t /*now_ms*/, bool /*idle*/) { return -1; }
};

// Locked mode (spec M3): every command runs at once on the store all threads share, holding the
// locks of the stripes its keys are in. Replies are always ready at once, so no slot is opened.
// Timers run on this thread's share of the stripes.
class LockedDispatcher final : public Dispatcher {
 public:
  LockedDispatcher(const cmd::CommandTable& table, store::StripedStore& store,
                   store::TimerShare share)
      : table_(table), store_(store), share_(share) {}

  bool command(Connection& /*conn*/, cmd::Args args, const Clock& clock, Buffer& out) override {
    return cmd::execute(table_, args, store_, clock, out);
  }

  int run_timers(std::int64_t now_ms, bool idle) override {
    // A round locks each stripe of the share in turn, about a microsecond in all: once per
    // millisecond at most while the loop is busy, so a loaded server doesn't pay it per batch.
    if (!idle && now_ms == last_round_ms_) {
      return last_timeout_ms_;
    }
    last_round_ms_ = now_ms;
    const store::TimerReport report = store_.run_timers(share_, now_ms, idle);
    // Other threads give keys in this share expiry times, so even with no deadline in sight the
    // loop looks again after kMaxTimerSleepMs.
    if (report.work_left) {
      last_timeout_ms_ = 0;
    } else if (report.next_expiry_ms) {
      last_timeout_ms_ = sleep_until_due(*report.next_expiry_ms - now_ms);
    } else {
      last_timeout_ms_ = kMaxTimerSleepMs;
    }
    return last_timeout_ms_;
  }

 private:
  const cmd::CommandTable& table_;
  store::StripedStore& store_;
  store::TimerShare share_;
  std::int64_t last_round_ms_ = -1;
  int last_timeout_ms_ = 0;
};

}  // namespace coreshard::server
