#include "server/loop.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <utility>

#include "server/conn.h"
#include "util/fd.h"

namespace coreshard::server {
namespace {

constexpr int kBacklog = 4096;  // spec M1 task 4; the kernel caps it at net.core.somaxconn
constexpr std::size_t kMaxEventsPerWait = 256;

// Keys in epoll_event.data. Connections are keyed by their ids, which count up from 1.
constexpr std::uint64_t kListenerKey = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kSignalKey = kListenerKey - 1;

[[noreturn]] void throw_errno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

sigset_t stop_signal_set() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGINT);
  sigaddset(&set, SIGTERM);
  return set;
}

UniqueFd make_epoll() {
  UniqueFd epoll(::epoll_create1(EPOLL_CLOEXEC));
  if (!epoll.valid()) {
    throw_errno("epoll_create1");
  }
  return epoll;
}

// A non-blocking TCP socket listening on 127.0.0.1:port.
UniqueFd listen_on(std::uint16_t port) {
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
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
    throw_errno("bind " + std::string(kListenAddress) + ":" + std::to_string(port));
  }
  if (::listen(socket.get(), kBacklog) != 0) {
    throw_errno("listen");
  }
  return socket;
}

std::uint16_t local_port(const UniqueFd& socket) {
  sockaddr_in address{};
  socklen_t length = sizeof address;
  if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
    throw_errno("getsockname");
  }
  return ntohs(address.sin_port);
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

StopSignals::StopSignals() {
  const sigset_t set = stop_signal_set();
  // The signal mask belongs to the thread; pthread_sigmask is the call that says so (the result
  // of sigprocmask is unspecified once a process has threads, as it will from M3 on).
  if (const int error = ::pthread_sigmask(SIG_BLOCK, &set, &previous_); error != 0) {
    throw std::system_error(error, std::generic_category(), "pthread_sigmask");
  }
  fd_.reset(::signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC));
  if (!fd_.valid()) {
    const int error = errno;
    ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);  // no destructor runs if we throw
    throw std::system_error(error, std::generic_category(), "signalfd");
  }
}

StopSignals::~StopSignals() {
  while (take() != 0) {
    // A signal still queued here would be delivered the moment it is unblocked, and its default
    // action ends the process. The loop is going away anyway, so drop it.
  }
  ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
}

int StopSignals::take() const noexcept {
  signalfd_siginfo info{};
  const ssize_t n = ::read(fd_.get(), &info, sizeof info);
  return n == static_cast<ssize_t>(sizeof info) ? static_cast<int>(info.ssi_signo) : 0;
}

EventLoop::EventLoop(const cmd::CommandTable& table, store::Store& store, std::uint16_t port,
                     ConnectionLimits limits)
    : epoll_(make_epoll()),
      listener_(listen_on(port)),
      port_(local_port(listener_)),
      env_{.table = table, .store = store, .clock = clock_},
      limits_(limits) {
  if (!epoll_add(epoll_, listener_.get(), {.key = kListenerKey, .events = EPOLLIN}) ||
      !epoll_add(epoll_, signals_.fd(), {.key = kSignalKey, .events = EPOLLIN})) {
    throw_errno("epoll_ctl");
  }
}

int EventLoop::run() {
  while (stop_signal_ == 0) {
    run_once(-1);
  }
  return stop_signal_;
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
    } else if (key == kSignalKey) {
      if (const int number = signals_.take(); number != 0 && stop_signal_ == 0) {
        stop_signal_ = number;
      }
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
