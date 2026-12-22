#include "server/loop.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stop_token>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "server/conn.h"
#include "util/fd.h"

namespace coreshard::server {
namespace {

constexpr int kBacklog = 4096;  // spec M1 task 4; the kernel caps it at net.core.somaxconn
constexpr std::size_t kMaxEventsPerWait = 256;

// Keys in epoll_event.data. Connections are keyed by their ids, which count up from 1.
constexpr std::uint64_t kListenerKey = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kWakeKey = kListenerKey - 1;

[[noreturn]] void throw_errno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

UniqueFd make_epoll() {
  UniqueFd epoll(::epoll_create1(EPOLL_CLOEXEC));
  if (!epoll.valid()) {
    throw_errno("epoll_create1");
  }
  return epoll;
}

UniqueFd make_eventfd() {
  UniqueFd fd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
  if (!fd.valid()) {
    throw_errno("eventfd");
  }
  return fd;
}

// A non-blocking TCP socket bound to 127.0.0.1:port, not yet listening.
UniqueFd bind_to(std::uint16_t port, bool reuse_port) {
  UniqueFd socket(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!socket.valid()) {
    throw_errno("socket");
  }
  // SO_REUSEADDR lets a restarted server bind its port at once, even while connections from the
  // previous run linger in TIME_WAIT. It does not let two live servers share a port.
  const int on = 1;
  if (::setsockopt(socket.get(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) != 0) {
    throw_errno("setsockopt(SO_REUSEADDR)");
  }
  if (reuse_port && ::setsockopt(socket.get(), SOL_SOCKET, SO_REUSEPORT, &on, sizeof on) != 0) {
    throw_errno("setsockopt(SO_REUSEPORT)");
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
    throw_errno("bind " + std::string(kListenAddress) + ":" + std::to_string(port));
  }
  return socket;
}

// What epoll should report for one descriptor, and the key its events come back tagged with.
struct Interest {
  std::uint64_t key = 0;
  std::uint32_t events = 0;
};

epoll_event to_event(Interest interest) {
  epoll_event event{};
  event.events = interest.events;
  event.data.u64 = interest.key;
  return event;
}

bool epoll_add(const UniqueFd& epoll, int fd, Interest interest) {
  epoll_event event = to_event(interest);
  return ::epoll_ctl(epoll.get(), EPOLL_CTL_ADD, fd, &event) == 0;
}

bool epoll_modify(const UniqueFd& epoll, int fd, Interest interest) {
  epoll_event event = to_event(interest);
  return ::epoll_ctl(epoll.get(), EPOLL_CTL_MOD, fd, &event) == 0;
}

}  // namespace

std::vector<UniqueFd> listen_reuseport(const ListenSpec& spec) {
  std::uint16_t port = spec.port;
  if (port != 0) {
    // SO_REUSEPORT lets any process of the same user join a port that is already listening and
    // take a share of its connections. A first bind without it fails if anyone holds the port, so
    // a second server (or a test racing for a "free" port) still gets "Address already in use".
    bind_to(port, /*reuse_port=*/false);  // the probe closes again at once
  }
  std::vector<UniqueFd> sockets;
  sockets.reserve(spec.count);
  for (std::size_t i = 0; i < spec.count; ++i) {
    UniqueFd socket = bind_to(port, /*reuse_port=*/true);
    if (::listen(socket.get(), kBacklog) != 0) {
      throw_errno("listen");
    }
    port = local_port(socket);  // after a port-0 bind, the rest join the port it was given
    sockets.push_back(std::move(socket));
  }
  return sockets;
}

std::uint16_t local_port(const UniqueFd& socket) {
  sockaddr_in address{};
  socklen_t length = sizeof address;
  if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
    throw_errno("getsockname");
  }
  return ntohs(address.sin_port);
}

EventLoop::EventLoop(const cmd::CommandTable& table, store::StripedStore& store, UniqueFd listener,
                     ConnectionLimits limits)
    : epoll_(make_epoll()),
      listener_(std::move(listener)),
      wake_(make_eventfd()),
      port_(local_port(listener_)),
      env_{.table = table, .store = store, .clock = clock_},
      limits_(limits) {
  if (!epoll_add(epoll_, listener_.get(), {.key = kListenerKey, .events = EPOLLIN}) ||
      !epoll_add(epoll_, wake_.get(), {.key = kWakeKey, .events = EPOLLIN})) {
    throw_errno("epoll_ctl");
  }
}

void EventLoop::run(std::stop_token stop) {
  // A std::jthread being destroyed (an exception during startup, say) triggers its stop token;
  // this turns that into request_stop(), so joining the thread can't wait forever.
  const std::stop_callback on_stop(std::move(stop), [this]() noexcept { request_stop(); });
  while (!stop_requested()) {
    run_once(-1);
  }
}

void EventLoop::request_stop() noexcept {
  stop_requested_.store(true, std::memory_order_release);
  const std::uint64_t one = 1;
  // write() could only fail if the counter overflowed, and every iteration that sees it resets it.
  [[maybe_unused]] const ssize_t written = ::write(wake_.get(), &one, sizeof one);
}

void EventLoop::run_once(int timeout_ms) {
  std::array<epoll_event, kMaxEventsPerWait> events;  // epoll_wait fills the first `ready`
  const int ready =
      ::epoll_wait(epoll_.get(), events.data(), static_cast<int>(events.size()), timeout_ms);
  if (ready < 0) {
    if (errno == EINTR) {
      return;  // e.g. the process was stopped and resumed (Ctrl-Z, then fg)
    }
    throw_errno("epoll_wait");
  }
  clock_.update();  // one clock reading per iteration (spec M1 task 8)
  for (const epoll_event& event : std::span(events).first(static_cast<std::size_t>(ready))) {
    const std::uint64_t key = event.data.u64;
    if (key == kListenerKey) {
      accept_connections();
    } else if (key == kWakeKey) {
      std::uint64_t count = 0;  // reset the eventfd; run() checks stop_requested() next
      [[maybe_unused]] const ssize_t got = ::read(wake_.get(), &count, sizeof count);
    } else if (const auto it = connections_.find(key); it != connections_.end()) {
      serve(it, event.events);
    }
    // Otherwise the connection closed earlier in this batch. Had epoll carried the fd instead of
    // an id, a new connection that reused the number could have received this stale event.
  }
}

// Accepts until EAGAIN (spec M1 task 4): with level-triggered epoll, a backlog left behind would
// only be reported again, but draining it costs one wake-up instead of many.
void EventLoop::accept_connections() {
  while (true) {
    UniqueFd socket(::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (!socket.valid()) {
      if (errno == EINTR || errno == ECONNABORTED) {
        continue;  // ECONNABORTED: that client gave up while it waited; take the next one
      }
      if (errno == EMFILE || errno == ENFILE) {
        // Out of file descriptors. The waiting client stays in the backlog, so level-triggered
        // epoll would report the listener again at once, forever: a busy loop. Stop watching it
        // until a connection closes and frees a descriptor.
        set_accepting(false);
      }
      return;  // EAGAIN: no one left; anything else (ENOBUFS, ENOMEM): retry next iteration
    }
    // TCP_NODELAY: send each reply at once. Otherwise Nagle's algorithm holds back a small write
    // while an earlier one is unacknowledged, which with delayed ACKs can stall a reply ~40 ms.
    const int on = 1;
    if (::setsockopt(socket.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on) != 0) {
      continue;  // the socket closes as `socket` goes out of scope
    }
    const std::uint64_t id = next_id_++;
    const int fd = socket.get();
    const auto it = connections_.try_emplace(id, std::move(socket), id, env_, limits_).first;
    if (!epoll_add(epoll_, fd, {.key = id, .events = EPOLLIN})) {
      connections_.erase(it);
      continue;
    }
    it->second.watching = EPOLLIN;
  }
}

void EventLoop::serve(ConnectionMap::iterator it, std::uint32_t events) {
  Watched& watched = it->second;
  watched.connection.on_events(events);
  const std::uint32_t wanted = watched.connection.interest();
  if (watched.connection.finished() ||
      (wanted != watched.watching &&
       !epoll_modify(epoll_, watched.connection.fd(), {.key = it->first, .events = wanted}))) {
    connections_.erase(it);  // closing the socket also removes it from the epoll set
    if (!accepting_) {
      set_accepting(true);  // a descriptor is free again
    }
    return;
  }
  watched.watching = wanted;
}

void EventLoop::set_accepting(bool on) {
  const std::uint32_t events = on ? static_cast<std::uint32_t>(EPOLLIN) : 0;
  if (epoll_modify(epoll_, listener_.get(), {.key = kListenerKey, .events = events})) {
    accepting_ = on;
  }
}

}  // namespace coreshard::server
