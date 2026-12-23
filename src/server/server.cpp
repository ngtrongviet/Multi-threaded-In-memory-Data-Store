#include "server/server.h"

#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "cmd/router.h"
#include "msg/mailbox.h"
#include "server/dispatch.h"
#include "server/shard.h"
#include "store/striped_store.h"

namespace coreshard::server {
namespace {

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

// Stripes per thread in locked mode (spec M3 task 3: S = 64·N). With many more stripes than
// threads, two threads rarely want the same stripe at once, even when every thread is busy.
constexpr std::size_t kStripesPerThread = 64;

void check_config(const ServerConfig& config) {
  if (config.threads == 0) {
    throw std::invalid_argument("a server needs at least one thread");
  }
  if (config.mode == Mode::kSharedNothing && config.threads > kMaxShards) {
    throw std::invalid_argument("sn mode allows at most " + std::to_string(kMaxShards) + " shards");
  }
  if (!config.cpus.empty() && config.cpus.size() != config.threads) {
    throw std::invalid_argument(std::to_string(config.cpus.size()) + " CPUs for " +
                                std::to_string(config.threads) + " threads: give one per thread");
  }
  for (const int cpu : config.cpus) {
    if (cpu < 0 || cpu >= CPU_SETSIZE) {
      throw std::invalid_argument("CPU " + std::to_string(cpu) + " is out of range");
    }
  }
}

// Lets `thread` run only on `cpu` (spec M3 task 2).
void pin(std::jthread& thread, std::size_t index, int cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<std::size_t>(cpu), &set);
  if (const int error = ::pthread_setaffinity_np(thread.native_handle(), sizeof set, &set);
      error != 0) {
    throw std::system_error(
        error, std::generic_category(),
        "pin thread " + std::to_string(index) + " to CPU " + std::to_string(cpu));
  }
}

}  // namespace

StopSignals::StopSignals() {
  const sigset_t set = stop_signal_set();
  // The signal mask belongs to the thread; pthread_sigmask is the call that says so (the result
  // of sigprocmask is unspecified once a process has threads).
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
    // action ends the process. The server is going away anyway, so drop it.
  }
  ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
}

int StopSignals::take() const noexcept {
  signalfd_siginfo info{};
  const ssize_t n = ::read(fd_.get(), &info, sizeof info);
  return n == static_cast<ssize_t>(sizeof info) ? static_cast<int>(info.ssi_signo) : 0;
}

Server::Server(const cmd::CommandTable& table, const ServerConfig& config)
    : failed_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)), cpus_(config.cpus) {
  if (!failed_.valid()) {
    throw_errno("eventfd");
  }
  check_config(config);
  std::vector<UniqueFd> listeners =
      listen_reuseport({.port = config.port, .count = config.threads});
  dispatchers_.reserve(config.threads);
  if (config.mode == Mode::kLocked) {
    striped_ = std::make_unique<store::StripedStore>(kStripesPerThread * config.threads);
    for (std::size_t i = 0; i < config.threads; ++i) {
      dispatchers_.push_back(std::make_unique<LockedDispatcher>(table, *striped_));
    }
  } else {
    mailbox_ = std::make_unique<msg::Mailbox>(config.threads, config.queue_capacity);
    for (std::size_t i = 0; i < config.threads; ++i) {
      dispatchers_.push_back(std::make_unique<ShardDispatcher>(
          static_cast<cmd::ShardId>(i), *mailbox_, table, config.overflow_limit));
    }
  }
  loops_.reserve(listeners.size());
  for (std::size_t i = 0; i < listeners.size(); ++i) {
    loops_.push_back(
        std::make_unique<EventLoop>(*dispatchers_[i], std::move(listeners[i]), config.limits));
  }
  errors_.resize(loops_.size());
}

Server::~Server() { stop(); }

void Server::start() {
  assert(threads_.empty() && "start() runs once");
  threads_.reserve(loops_.size());
  for (std::size_t i = 0; i < loops_.size(); ++i) {
    threads_.emplace_back([this, i](std::stop_token stop) {
      try {
        loops_[i]->run(std::move(stop));
      } catch (...) {
        // An exception must not leave the thread (that would call std::terminate). Hand it to the
        // main thread, which stops the others and rethrows it from wait_for_stop_signal().
        errors_[i] = std::current_exception();
        const std::uint64_t one = 1;
        [[maybe_unused]] const ssize_t written = ::write(failed_.get(), &one, sizeof one);
      }
    });
    if (!cpus_.empty()) {
      pin(threads_.back(), i, cpus_[i]);
    }
  }
}

int Server::wait_for_stop_signal() {
  std::array<pollfd, 2> watched{{{.fd = signals_.fd(), .events = POLLIN, .revents = 0},
                                 {.fd = failed_.get(), .events = POLLIN, .revents = 0}}};
  int number = 0;
  while (number == 0) {
    if (::poll(watched.data(), watched.size(), -1) < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw_errno("poll");
    }
    if (watched[1].revents != 0) {
      break;  // a loop thread failed
    }
    number = signals_.take();
  }
  stop();
  for (const std::exception_ptr& error : errors_) {  // safe to read: every thread has joined
    if (error) {
      std::rethrow_exception(error);
    }
  }
  return number;
}

void Server::stop() {
  for (const auto& loop : loops_) {
    loop->request_stop();
  }
  threads_.clear();  // each std::jthread joins as it's destroyed
}

std::vector<int> Server::cpus_of(std::size_t index) {
  cpu_set_t set;
  CPU_ZERO(&set);
  if (const int error =
          ::pthread_getaffinity_np(threads_.at(index).native_handle(), sizeof set, &set);
      error != 0) {
    throw std::system_error(error, std::generic_category(), "pthread_getaffinity_np");
  }
  std::vector<int> cpus;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &set)) {
      cpus.push_back(cpu);
    }
  }
  return cpus;
}

std::vector<std::size_t> Server::connection_counts() const {
  std::vector<std::size_t> counts;
  counts.reserve(loops_.size());
  for (const auto& loop : loops_) {
    counts.push_back(loop->connection_count());
  }
  return counts;
}

}  // namespace coreshard::server
