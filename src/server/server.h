// The server process: N event-loop threads, each with its own epoll instance and its own
// listening socket on the shared port (SO_REUSEPORT, so the kernel spreads new connections across
// them). In locked mode (spec M3) they all serve one striped store; in sn mode (spec M4) each
// owns a shard of the keys and they exchange messages through a mailbox. The main thread only
// waits for SIGINT or SIGTERM, then stops and joins the loops.
#pragma once

#include <signal.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <thread>
#include <vector>

#include "cmd/table.h"
#include "msg/mailbox.h"
#include "server/conn.h"
#include "server/dispatch.h"
#include "server/loop.h"
#include "server/options.h"
#include "server/shard.h"
#include "store/striped_store.h"
#include "util/fd.h"

namespace coreshard::server {

// SIGINT and SIGTERM as a readable file descriptor. Construction blocks both signals for the
// calling thread, so they wait for the descriptor instead of killing the process; destruction
// discards any still queued and restores the previous signal mask. Threads started while it exists
// inherit the blocked mask, so a signal sent to the process waits for this descriptor whichever
// thread the kernel would have picked.
class StopSignals {
 public:
  StopSignals();
  ~StopSignals();
  StopSignals(const StopSignals&) = delete;
  StopSignals& operator=(const StopSignals&) = delete;
  StopSignals(StopSignals&&) = delete;
  StopSignals& operator=(StopSignals&&) = delete;

  [[nodiscard]] int fd() const noexcept { return fd_.get(); }

  // The number of the next queued signal, or 0 if none is queued.
  [[nodiscard]] int take() const noexcept;

 private:
  sigset_t previous_{};
  UniqueFd fd_;
};

// Stripes per thread in locked mode (spec M3 task 3: S = 64·N). With many more stripes than
// threads, two threads rarely want the same stripe at once, even when every thread is busy.
inline constexpr std::size_t kStripesPerThread = 64;

struct ServerConfig {
  Mode mode = Mode::kLocked;
  std::uint16_t port = 0;   // 0: any free port, which tests use
  std::size_t threads = 1;  // in sn mode, shards: at most kMaxShards
  std::vector<int> cpus{};  // empty: no pinning; otherwise thread i runs only on cpus[i]
  std::size_t queue_capacity = kDefaultQueueCapacity;  // sn: messages per ring, a power of two
  // sn: a shard stops reading its sockets while more messages than this wait for one ring
  // (spec M4 task 7). Tests lower it to reach the back-pressure path with little traffic.
  std::size_t overflow_limit = 10'000;
  ShardTuning tuning{};  // sn: M7's candidate optimisations, all off by default
  ConnectionLimits limits{};
  // locked: S = stripes_per_thread × threads. Tests that send DBSIZE or FLUSHALL to several
  // threads lower it to keep S at 64: those commands hold every stripe, and TSan's deadlock
  // detector aborts on a thread holding more than 64 locks (docs/TESTING.md, Threads (M3)).
  std::size_t stripes_per_thread = kStripesPerThread;
};

class Server {
 public:
  // Blocks SIGINT and SIGTERM for the calling thread (StopSignals), binds one listening socket per
  // thread, and builds the keys' storage and the loops; no thread runs yet. `table` must outlive
  // the server. Throws std::system_error if the port is taken, std::invalid_argument for an
  // impossible config (the wrong number of CPUs, too many shards...).
  Server(const cmd::CommandTable& table, const ServerConfig& config);
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  Server(Server&&) = delete;
  Server& operator=(Server&&) = delete;
  ~Server();  // stops and joins every loop thread

  [[nodiscard]] std::uint16_t port() const noexcept { return loops_.front()->port(); }
  [[nodiscard]] std::size_t thread_count() const noexcept { return loops_.size(); }
  // Locked mode: the striped store's stripe count (64 per thread). 0 in sn mode.
  [[nodiscard]] std::size_t stripe_count() const noexcept {
    return striped_ ? striped_->stripe_count() : 0;
  }

  // Starts one thread per loop, pinned to config.cpus[i] when CPUs were given (spec M3 task 2).
  // Call it once. Throws std::system_error if pinning fails; the threads already started stop
  // when the server is destroyed.
  void start();

  // Waits until SIGINT or SIGTERM arrives, or until a loop thread fails, then stops every loop
  // and joins its thread. Returns the signal's number, or rethrows the failed thread's exception.
  int wait_for_stop_signal();

  // Stops every loop and joins its thread. Calling it again does nothing.
  void stop();

  // For tests. While the threads run: the CPUs thread `index` may run on.
  [[nodiscard]] std::vector<int> cpus_of(std::size_t index);
  // For tests. After stop(): how many connections each loop held when it stopped.
  [[nodiscard]] std::vector<std::size_t> connection_counts() const;

 private:
  StopSignals signals_;  // first: blocked before any thread exists, restored last
  UniqueFd failed_;      // an eventfd that a loop thread writes if its run() throws
  // The keys, by mode: one striped store, or a mailbox between shards that own their keys. Both
  // are declared before the dispatchers and loops that use them, so they are destroyed after.
  std::unique_ptr<store::StripedStore> striped_;
  std::unique_ptr<msg::Mailbox> mailbox_;
  std::vector<std::unique_ptr<Dispatcher>> dispatchers_;  // one per loop
  std::vector<std::unique_ptr<EventLoop>> loops_;
  std::vector<std::exception_ptr> errors_;  // one per thread: set before failed_ is written
  std::vector<int> cpus_;
  std::vector<std::jthread> threads_;  // last, so destroyed first: stopped and joined
};

}  // namespace coreshard::server
