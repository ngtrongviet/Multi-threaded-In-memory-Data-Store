// The event loop (spec M1 task 4): one thread, one level-triggered epoll instance, a listening
// socket, every client connection, and a signalfd for SIGINT and SIGTERM.
#pragma once

#include <signal.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "cmd/table.h"
#include "server/conn.h"
#include "store/store.h"
#include "util/clock.h"
#include "util/fd.h"

namespace coreshard::server {

// The server listens on loopback only. It has no authentication, so it must not be reachable from
// other machines; every client in this project (tests, redis-cli, memtier, the load generator)
// runs on the same host.
inline constexpr std::string_view kListenAddress = "127.0.0.1";

// SIGINT and SIGTERM as a readable file descriptor. Construction blocks both signals for the
// calling thread, so they wait for the descriptor instead of killing the process; destruction
// discards any still queued and restores the previous signal mask. As a class of its own, it
// also restores the mask when an EventLoop constructor throws after creating it.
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

class EventLoop {
 public:
  // Listens on 127.0.0.1:`port` with SO_REUSEADDR and a backlog of 4096; port 0 asks the kernel
  // for any free port, which tests use. Throws std::system_error if that fails, for example when
  // another process holds the port.
  EventLoop(const cmd::CommandTable& table, store::Store& store, std::uint16_t port,
            ConnectionLimits limits = {});
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;
  EventLoop(EventLoop&&) = delete;
  EventLoop& operator=(EventLoop&&) = delete;
  ~EventLoop() = default;  // members close every connection, the listener and the epoll fd

  // The port actually listened on.
  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

  // Serves clients until SIGINT or SIGTERM arrives, then returns that signal's number.
  int run();

  // One iteration: waits up to `timeout_ms` (-1: no limit) for events, then handles them all.
  // run() repeats it; tests call it directly to interleave client and server steps.
  void run_once(int timeout_ms);

  // The signal that stopped the loop, or 0 while none has arrived.
  [[nodiscard]] int stop_signal() const noexcept { return stop_signal_; }
  [[nodiscard]] std::size_t connection_count() const noexcept { return connections_.size(); }
  // False while accepting is paused because the process ran out of file descriptors.
  [[nodiscard]] bool accepting() const noexcept { return accepting_; }

 private:
  // A connection and the events epoll currently watches for it.
  struct Watched {
    Watched(UniqueFd socket, std::uint64_t id, CommandEnv env, ConnectionLimits limits)
        : connection(std::move(socket), id, env, limits) {}
    Connection connection;
    std::uint32_t watching = 0;
  };

  using ConnectionMap = std::unordered_map<std::uint64_t, Watched>;

  void accept_connections();
  void serve(ConnectionMap::iterator it, std::uint32_t events);
  void set_accepting(bool on);

  StopSignals signals_;  // first: blocked before anything else exists, restored last
  UniqueFd epoll_;
  UniqueFd listener_;
  std::uint16_t port_ = 0;
  RealClock clock_;
  CommandEnv env_;
  ConnectionLimits limits_;
  ConnectionMap connections_;  // by id, never by fd
  std::uint64_t next_id_ = 1;
  bool accepting_ = true;
  int stop_signal_ = 0;
};

}  // namespace coreshard::server
