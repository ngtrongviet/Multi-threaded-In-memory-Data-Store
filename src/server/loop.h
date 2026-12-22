// The event loop (spec M1 task 4): one thread, one level-triggered epoll instance, one listening
// socket and the connections it accepted. In locked mode (spec M3) the server runs N of them on N
// threads, each with its own listening socket on the same port (SO_REUSEPORT), all sharing one
// striped store.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cmd/table.h"
#include "server/conn.h"
#include "store/striped_store.h"
#include "util/clock.h"
#include "util/fd.h"

namespace coreshard::server {

// The server listens on loopback only. It has no authentication, so it must not be reachable from
// other machines; every client in this project (tests, redis-cli, memtier, the load generator)
// runs on the same host.
inline constexpr std::string_view kListenAddress = "127.0.0.1";

// Which listening sockets to open. A struct, not two parameters: a port and a count are both
// integers, and listen_reuseport(4, 7379) would compile (clang-tidy's
// bugprone-easily-swappable-parameters). Designated initializers name each one at the call site.
struct ListenSpec {
  std::uint16_t port = 0;  // 0: any free port, which tests use
  std::size_t count = 1;
};

// spec.count listening sockets on 127.0.0.1:spec.port, non-blocking, backlog 4096, all with
// SO_REUSEPORT so the kernel spreads new connections across them (spec M3 task 1). Throws
// std::system_error if the port is taken, by any process.
[[nodiscard]] std::vector<UniqueFd> listen_reuseport(const ListenSpec& spec);

// The port a bound socket listens on.
[[nodiscard]] std::uint16_t local_port(const UniqueFd& socket);

class EventLoop {
 public:
  // Serves the clients that connect to `listener` (one of listen_reuseport()'s sockets).
  EventLoop(const cmd::CommandTable& table, store::StripedStore& store, UniqueFd listener,
            ConnectionLimits limits = {});
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;
  EventLoop(EventLoop&&) = delete;
  EventLoop& operator=(EventLoop&&) = delete;
  ~EventLoop() = default;  // members close every connection, the listener and the epoll fd

  // The port this loop's listener is bound to.
  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

  // Serves clients until request_stop() is called, or `stop` is triggered (a std::jthread's own
  // stop token, so destroying the thread stops the loop it runs).
  void run(std::stop_token stop = {});

  // Makes run() return after the iteration in progress. Safe from any thread: it sets a flag and
  // writes the loop's eventfd, which wakes the loop from epoll_wait.
  void request_stop() noexcept;
  [[nodiscard]] bool stop_requested() const noexcept {
    return stop_requested_.load(std::memory_order_acquire);
  }

  // One iteration: waits up to `timeout_ms` (-1: no limit) for events, then handles them all.
  // run() repeats it; tests call it directly to interleave client and server steps.
  void run_once(int timeout_ms);

  // The two below read state that only the loop's own thread changes: call them from that
  // thread, or once run() has returned.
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

  UniqueFd epoll_;
  UniqueFd listener_;
  UniqueFd wake_;  // an eventfd: request_stop() writes it so epoll_wait returns
  std::uint16_t port_ = 0;
  RealClock clock_;
  CommandEnv env_;
  ConnectionLimits limits_;
  ConnectionMap connections_;  // by id, never by fd
  std::uint64_t next_id_ = 1;
  bool accepting_ = true;
  std::atomic<bool> stop_requested_{false};
};

}  // namespace coreshard::server
