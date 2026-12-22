// The server process in locked mode (spec M3): N event-loop threads, each with its own epoll
// instance and its own listening socket on the shared port (SO_REUSEPORT, so the kernel spreads new
// connections across them), all serving one striped store. The main thread only waits for SIGINT
// or SIGTERM, then stops and joins the loops.
#pragma once

#include <signal.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <thread>
#include <vector>

#include "cmd/table.h"
#include "server/conn.h"
#include "server/loop.h"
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

struct ServerConfig {
  std::uint16_t port = 0;  // 0: any free port, which tests use
  std::size_t threads = 1;
  std::vector<int> cpus{};  // empty: no pinning; otherwise thread i runs only on cpus[i]
  ConnectionLimits limits{};
};

class Server {
 public:
  // Blocks SIGINT and SIGTERM for the calling thread (StopSignals), binds one listening socket per
  // thread and builds the loops; no thread runs yet. Throws std::system_error if the port is taken,
  // std::invalid_argument for a config that names the wrong number of CPUs.
  Server(const cmd::CommandTable& table, store::StripedStore& store, const ServerConfig& config);
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  Server(Server&&) = delete;
  Server& operator=(Server&&) = delete;
  ~Server();  // stops and joins every loop thread

  [[nodiscard]] std::uint16_t port() const noexcept { return loops_.front()->port(); }
  [[nodiscard]] std::size_t thread_count() const noexcept { return loops_.size(); }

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
  std::vector<std::unique_ptr<EventLoop>> loops_;
  std::vector<std::exception_ptr> errors_;  // one per thread: set before failed_ is written
  std::vector<int> cpus_;
  std::vector<std::jthread> threads_;  // last, so destroyed first: stopped and joined
};

}  // namespace coreshard::server
