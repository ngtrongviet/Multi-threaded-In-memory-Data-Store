// The event loop (spec M1 task 4): one thread, one level-triggered epoll instance, one listening
// socket and the connections it accepted. The server runs N of them on N threads, each with its own
// listening socket on the same port (SO_REUSEPORT). What a command does is the dispatcher's
// business: run it on the striped store every loop shares (locked mode, spec M3), or route it to
// the shard that owns its keys (sn mode, spec M4), in which case the loop also watches the shard's
// inbox and holds back reading while its outgoing messages pile up.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "msg/messages.h"
#include "server/conn.h"
#include "server/dispatch.h"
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

class EventLoop final : private ResponseSink {
 public:
  // Serves the clients that connect to `listener` (one of listen_reuseport()'s sockets), running
  // their commands through `dispatcher`, which must outlive the loop.
  EventLoop(Dispatcher& dispatcher, UniqueFd listener, ConnectionLimits limits = {});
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

  // One iteration: waits up to `timeout_ms` (-1: no limit) for events, handles them all, then
  // lets the dispatcher exchange messages with other shards. run() repeats it, polling instead of
  // waiting while the dispatcher is busy; tests call it directly to interleave client and server.
  void run_once(int timeout_ms);

  // The two below read state that only the loop's own thread changes: call them from that
  // thread, or once run() has returned.
  [[nodiscard]] std::size_t connection_count() const noexcept { return connections_.size(); }
  // False while accepting is paused because the process ran out of file descriptors.
  [[nodiscard]] bool accepting() const noexcept { return accepting_; }
  // True while reading is paused because the dispatcher is backlogged (invariant 5).
  [[nodiscard]] bool reading_paused() const noexcept { return reading_paused_; }

 private:
  // A connection and the events epoll currently watches for it.
  struct Watched {
    Watched(UniqueFd socket, std::uint64_t id, CommandEnv env, ConnectionLimits limits)
        : connection(std::move(socket), id, env, limits) {}
    Connection connection;
    std::uint32_t watching = 0;
    bool delivered = false;  // got replies from other shards this iteration: send them
  };

  using ConnectionMap = std::unordered_map<std::uint64_t, Watched>;

  // ResponseSink: a reply from another shard for one of this loop's connections.
  void deliver(const msg::ReplyAddress& to, std::string_view reply) override;

  void accept_connections();
  void serve(ConnectionMap::iterator it, std::uint32_t events);
  void send_delivered();      // sends what deliver() completed this iteration
  void apply_backpressure();  // pauses or resumes reading as the dispatcher asks
  [[nodiscard]] std::uint32_t wanted(const Connection& connection) const noexcept;
  void set_accepting(bool on);

  UniqueFd epoll_;
  UniqueFd listener_;
  UniqueFd wake_;  // an eventfd: request_stop() writes it so epoll_wait returns
  std::uint16_t port_ = 0;
  RealClock clock_;
  Dispatcher& dispatcher_;
  CommandEnv env_;
  ConnectionLimits limits_;
  ConnectionMap connections_;             // by id, never by fd
  std::vector<std::uint64_t> delivered_;  // ids of connections that deliver() reached
  std::uint64_t next_id_ = 1;  // never reused, so a late reply can't reach a newer connection
  bool accepting_ = true;
  bool reading_paused_ = false;
  // How long the dispatcher's timers allowed the loop to sleep last time (run_timers()). It starts
  // at 0 so that the first iteration runs them: in locked mode a thread nobody connects to must
  // still expire the keys in its share of the stripes.
  int timer_timeout_ms_ = 0;
  std::atomic<bool> stop_requested_{false};
};

}  // namespace coreshard::server
