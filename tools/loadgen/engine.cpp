#include "loadgen/engine.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <exception>
#include <latch>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "loadgen/reply.h"
#include "loadgen/schedule.h"
#include "util/fd.h"

namespace coreshard::loadgen {
namespace {

using SteadyClock = std::chrono::steady_clock;

constexpr int kMaxEvents = 256;
constexpr std::size_t kReadChunk = std::size_t{64} * 1024;
constexpr double kMaxWaitNs = 10e6;  // wake at least every 10 ms to notice a phase change
constexpr double kPreloadTimeoutNs = 600e9;
constexpr double kNever = std::numeric_limits<double>::infinity();

struct InFlight {
  double intended_ns = 0.0;  // open loop: the schedule's time; otherwise when it was sent
  double sent_ns = 0.0;      // the loop pass that wrote it to the socket (or began to, if full)
  bool measured = false;     // due (open) or sent (closed) inside the measured window
};

// The requests in flight on one connection, oldest first. Replies come back in request order, so
// each reply belongs to the oldest one. Capacity: the pipeline depth.
class InFlightRing {
 public:
  explicit InFlightRing(unsigned capacity) : slots_(capacity) {}

  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  [[nodiscard]] bool full() const noexcept { return size_ == slots_.size(); }
  void push(InFlight request) noexcept {
    slots_[(head_ + size_) % slots_.size()] = request;
    ++size_;
  }
  InFlight pop() noexcept {
    const InFlight oldest = slots_[head_];
    head_ = (head_ + 1) % slots_.size();
    --size_;
    return oldest;
  }

 private:
  std::vector<InFlight> slots_;
  std::size_t head_ = 0;
  std::size_t size_ = 0;
};

struct Connection {
  Connection(unsigned pipeline, Rng key_rng) : in_flight(pipeline), keys(key_rng) {}

  UniqueFd fd;
  std::string out;  // requests not yet written, from out_sent on
  std::size_t out_sent = 0;
  std::string in;  // bytes received and not yet matched to a reply
  InFlightRing in_flight;
  PoissonSchedule schedule;   // open loop; otherwise empty, with no events
  Rng keys;                   // commands and keys, a stream apart from the schedule's
  double window_free_ns = 0;  // when a full pipeline last got room: the start of send lag
  bool watching_out = false;  // EPOLLOUT registered
  std::uint64_t next_id = 0;  // preload: this connection's slice of the key ids
  std::uint64_t end_id = 0;
};

struct ThreadResult {
  Histogram latency;
  Histogram latency_from_send;
  Histogram send_lag;
  std::uint64_t scheduled = 0;
  std::uint64_t completed = 0;
  std::uint64_t error_replies = 0;
  std::uint64_t connection_errors = 0;
  double cpu_fraction = 0.0;
  std::string failure;
};

double thread_cpu_ns() noexcept {
  timespec now{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
  return static_cast<double>(now.tv_sec) * 1e9 + static_cast<double>(now.tv_nsec);
}

[[noreturn]] void throw_errno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

UniqueFd connect_to(const Config& config) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(config.port);
  if (inet_pton(AF_INET, config.host.c_str(), &address.sin_addr) != 1) {
    throw std::invalid_argument("not an IPv4 address: " + config.host);
  }
  UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  if (!fd.valid()) {
    throw_errno("socket");
  }
  // A blocking connect, before the run's clock starts: connection setup is never measured.
  if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    throw_errno("connect to " + config.host + ":" + std::to_string(config.port));
  }
  const int one = 1;
  if (::setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
    throw_errno("TCP_NODELAY");
  }
  const int flags = ::fcntl(fd.get(), F_GETFL);
  if (flags < 0 || ::fcntl(fd.get(), F_SETFL, flags | O_NONBLOCK) != 0) {
    throw_errno("O_NONBLOCK");
  }
  return fd;
}

class ThreadRunner {
 public:
  ThreadRunner(const Config& config, const Workload& workload, unsigned index, ThreadResult& out)
      : config_(config), workload_(workload), index_(index), out_(out) {}

  // Opens this thread's connections. Runs before the shared start, so the run's clock never
  // includes a connect.
  void connect_all() {
    epoll_.reset(::epoll_create1(EPOLL_CLOEXEC));
    if (!epoll_.valid()) {
      throw_errno("epoll_create1");
    }
    connections_.reserve(config_.connections);
    const std::uint64_t total = std::uint64_t{config_.threads} * config_.connections;
    const KeySpace& keys = config_.workload.keys;
    for (unsigned i = 0; i < config_.connections; ++i) {
      const std::uint64_t global = std::uint64_t{index_} * config_.connections + i;
      Connection& connection = connections_.emplace_back(
          config_.pipeline, Rng(derive_seed(config_.seed, {index_, i, 1})));
      connection.fd = connect_to(config_);
      if (config_.mode == Mode::Open) {
        connection.schedule = PoissonSchedule(config_.rate / static_cast<double>(total),
                                              Rng(derive_seed(config_.seed, {index_, i, 2})));
      } else if (config_.mode == Mode::Preload) {
        connection.next_id = keys.first + keys.count * global / total;
        connection.end_id = keys.first + keys.count * (global + 1) / total;
      }
      epoll_event event{};
      event.events = EPOLLIN;
      event.data.u32 = i;
      if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, connection.fd.get(), &event) != 0) {
        throw_errno("epoll_ctl");
      }
    }
  }

  void run(SteadyClock::time_point epoch) {
    epoch_ = epoch;
    // Named, so the benchmark scripts can find each thread's CPU time in /proc.
    const std::string name = "loadgen-" + std::to_string(index_);
    ::pthread_setname_np(::pthread_self(), name.c_str());
    // Wake-ups land within 1 ns of the timeout asked for, rather than the default 50 us of timer
    // slack, which would add straight to the send lag. Per thread, so each thread sets its own.
    ::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
    if (config_.mode == Mode::Preload) {
      phases_ = {.measure_from = 0.0, .end = kNever, .drain_end = kPreloadTimeoutNs};
    } else {
      const double measure_from = config_.warmup_s * 1e9;
      const double end = measure_from + config_.duration_s * 1e9;
      phases_ = {
          .measure_from = measure_from, .end = end, .drain_end = end + config_.drain_s * 1e9};
    }
    loop();
    if (config_.mode == Mode::Open) {
      count_never_sent();
    }
  }

 private:
  struct Phases {
    double measure_from = 0.0;
    double end = 0.0;
    double drain_end = 0.0;
  };

  [[nodiscard]] double elapsed_ns() const noexcept {
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now() - epoch_).count());
  }

  void loop() {
    std::array<epoll_event, kMaxEvents> events{};
    double cpu_from = 0.0;
    double wall_from = 0.0;
    bool window_open = false;
    bool window_closed = false;
    for (;;) {
      const double now = elapsed_ns();
      if (!window_open && now >= phases_.measure_from) {
        window_open = true;
        cpu_from = thread_cpu_ns();
        wall_from = now;
      }
      if (window_open && !window_closed && now >= phases_.end) {
        window_closed = true;
        out_.cpu_fraction = (thread_cpu_ns() - cpu_from) / std::max(now - wall_from, 1.0);
      }
      if (now >= phases_.drain_end || !out_.failure.empty()) {
        break;
      }
      bool all_done = true;
      double next_due = kNever;
      for (Connection& connection : connections_) {
        fill(connection, now);
        flush(connection);
        if (!out_.failure.empty()) {
          break;
        }
        all_done = all_done && done(connection, now);
        if (config_.mode == Mode::Open && !connection.in_flight.full()) {
          const double due = connection.schedule.next_ns();
          if (due < phases_.end) {
            next_due = std::min(next_due, due);
          }
        }
      }
      if (all_done || !out_.failure.empty()) {
        break;
      }
      wait(next_due, now, events);
    }
    if (window_open && !window_closed) {  // the drain ran out, or a thread failed
      out_.cpu_fraction = (thread_cpu_ns() - cpu_from) / std::max(elapsed_ns() - wall_from, 1.0);
    }
  }

  // Sleeps until the next request is due, a phase changes or a socket is ready, then handles what
  // is ready.
  void wait(double next_due, double now, std::array<epoll_event, kMaxEvents>& events) {
    double until = std::min(next_due, now + kMaxWaitNs);
    for (const double boundary : {phases_.measure_from, phases_.end, phases_.drain_end}) {
      if (boundary > now) {
        until = std::min(until, boundary);
      }
    }
    const double wait_ns = std::max(until - now, 0.0);
    timespec timeout{};
    timeout.tv_sec = static_cast<time_t>(wait_ns / 1e9);
    timeout.tv_nsec = static_cast<long>(std::fmod(wait_ns, 1e9));
    const int ready = ::epoll_pwait2(epoll_.get(), events.data(), kMaxEvents, &timeout, nullptr);
    if (ready < 0) {
      if (errno == EINTR) {
        return;
      }
      throw_errno("epoll_pwait2");
    }
    const double woke = elapsed_ns();
    for (int i = 0; i < ready; ++i) {
      Connection& connection = connections_[events[static_cast<std::size_t>(i)].data.u32];
      const std::uint32_t flags = events[static_cast<std::size_t>(i)].events;
      if ((flags & (EPOLLIN | EPOLLERR | EPOLLHUP)) != 0U) {
        read_replies(connection, woke);
      }
      if ((flags & EPOLLOUT) != 0U && out_.failure.empty()) {
        flush(connection);
      }
    }
  }

  // Queues every request that is due on this connection and has room in its pipeline.
  void fill(Connection& connection, double now) {
    while (!connection.in_flight.full()) {
      double intended = now;
      bool measured = false;
      switch (config_.mode) {
        case Mode::Open: {
          PoissonSchedule& schedule = connection.schedule;
          intended = schedule.next_ns();
          if (intended > now || intended >= phases_.end) {
            return;
          }
          measured = intended >= phases_.measure_from;
          if (measured) {
            // Waiting for room in a full pipeline is the server's doing, and latency already
            // includes it; send lag is only what this thread added on top.
            const double sendable = std::max(intended, connection.window_free_ns);
            out_.send_lag.record(std::llround(now - sendable));
          }
          workload_.append_request(connection.out, connection.keys);
          schedule.advance();
          break;
        }
        case Mode::Closed:
          if (now >= phases_.end) {
            return;
          }
          measured = now >= phases_.measure_from;
          workload_.append_request(connection.out, connection.keys);
          break;
        case Mode::Preload:
          if (connection.next_id >= connection.end_id) {
            return;
          }
          measured = true;
          workload_.append_set(connection.out, connection.next_id++);
          break;
      }
      if (measured) {
        ++out_.scheduled;
      }
      connection.in_flight.push({.intended_ns = intended, .sent_ns = now, .measured = measured});
    }
  }

  void flush(Connection& connection) {
    while (connection.out_sent < connection.out.size()) {
      const ssize_t sent = ::send(connection.fd.get(), connection.out.data() + connection.out_sent,
                                  connection.out.size() - connection.out_sent, MSG_NOSIGNAL);
      if (sent > 0) {
        connection.out_sent += static_cast<std::size_t>(sent);
        continue;
      }
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        watch_out(connection, true);
        return;
      }
      fail("send: " + std::generic_category().message(errno));
      return;
    }
    connection.out.clear();
    connection.out_sent = 0;
    watch_out(connection, false);
  }

  void read_replies(Connection& connection, double now) {
    for (;;) {
      const ssize_t got = ::recv(connection.fd.get(), read_buffer_.data(), read_buffer_.size(), 0);
      if (got > 0) {
        connection.in.append(read_buffer_.data(), static_cast<std::size_t>(got));
        continue;
      }
      if (got < 0 && errno == EINTR) {
        continue;
      }
      if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        break;
      }
      fail(got == 0 ? std::string("the server closed a connection")
                    : "recv: " + std::generic_category().message(errno));
      return;
    }
    std::size_t used = 0;
    try {
      while (auto reply = scan_reply(std::string_view(connection.in).substr(used))) {
        if (connection.in_flight.empty()) {
          fail("a reply to no request");
          return;
        }
        used += reply->size;
        const InFlight request = connection.in_flight.pop();
        connection.window_free_ns = now;
        if (reply->error) {
          ++out_.error_replies;
        }
        if (request.measured) {
          ++out_.completed;
          out_.latency.record(std::llround(now - request.intended_ns));
          out_.latency_from_send.record(std::llround(now - request.sent_ns));
        }
      }
    } catch (const ProtocolError& error) {
      fail(std::string("protocol error: ") + error.what());
      return;
    }
    connection.in.erase(0, used);
  }

  // Done: nothing in flight or unsent, and no request left to send.
  [[nodiscard]] bool done(const Connection& connection, double now) const {
    if (!connection.in_flight.empty() || connection.out_sent < connection.out.size()) {
      return false;
    }
    switch (config_.mode) {
      case Mode::Open:
        return connection.schedule.next_ns() >= phases_.end;
      case Mode::Closed:
        return now >= phases_.end;
      case Mode::Preload:
        return connection.next_id >= connection.end_id;
    }
    return true;
  }

  // Open loop: requests due in the window that never went out (the drain ran out with the
  // pipeline still full) were due all the same: they count as scheduled and not completed.
  void count_never_sent() {
    for (Connection& connection : connections_) {
      PoissonSchedule& schedule = connection.schedule;
      while (schedule.next_ns() < phases_.end) {
        if (schedule.next_ns() >= phases_.measure_from) {
          ++out_.scheduled;
        }
        schedule.advance();
      }
    }
  }

  void watch_out(Connection& connection, bool on) {
    if (connection.watching_out == on) {
      return;
    }
    epoll_event event{};
    event.events = on ? (EPOLLIN | EPOLLOUT) : EPOLLIN;
    event.data.u32 = static_cast<std::uint32_t>(&connection - connections_.data());
    if (::epoll_ctl(epoll_.get(), EPOLL_CTL_MOD, connection.fd.get(), &event) != 0) {
      fail("epoll_ctl: " + std::generic_category().message(errno));
      return;
    }
    connection.watching_out = on;
  }

  void fail(std::string why) {
    ++out_.connection_errors;
    if (out_.failure.empty()) {
      out_.failure = std::move(why);
    }
  }

  const Config& config_;
  const Workload& workload_;
  unsigned index_;
  ThreadResult& out_;
  UniqueFd epoll_;
  std::vector<Connection> connections_;
  std::vector<char> read_buffer_ = std::vector<char>(kReadChunk);
  SteadyClock::time_point epoch_{};
  Phases phases_{};
};

void check(const Config& config) {
  if (config.threads == 0 || config.connections == 0 || config.pipeline == 0) {
    throw std::invalid_argument("threads, connections and pipeline must be at least 1");
  }
  if (config.mode == Mode::Open && !(config.rate > 0.0)) {
    throw std::invalid_argument("an open-loop run needs a positive rate");
  }
  if (config.mode != Mode::Preload && !(config.duration_s > 0.0)) {
    throw std::invalid_argument("the measured window must be longer than 0 s");
  }
  if (config.warmup_s < 0.0 || config.drain_s < 0.0) {
    throw std::invalid_argument("warm-up and drain can't be negative");
  }
  if (config.mode == Mode::Preload &&
      config.workload.keys.count < std::uint64_t{config.threads} * config.connections) {
    throw std::invalid_argument("preload: fewer keys than connections");
  }
}

}  // namespace

Result run(const Config& config) {
  check(config);
  const Workload workload(config.workload);  // a Zipf setup sums `keys` terms once, here
  std::vector<ThreadResult> results(config.threads);
  std::vector<std::exception_ptr> setup_errors(config.threads);  // kept whole, to rethrow as is
  std::latch connected(config.threads);
  std::latch start(1);
  SteadyClock::time_point epoch{};
  bool abort = false;  // a thread couldn't connect: the others don't start either
  {
    std::vector<std::jthread> threads;
    threads.reserve(config.threads);
    for (unsigned t = 0; t < config.threads; ++t) {
      threads.emplace_back([&, t] {
        ThreadRunner runner(config, workload, t, results[t]);
        try {
          runner.connect_all();
        } catch (...) {
          setup_errors[t] = std::current_exception();
        }
        connected.count_down();
        start.wait();  // the latch orders these reads of `epoch` and `abort` after the writes
        if (abort) {
          return;
        }
        try {
          runner.run(epoch);
        } catch (const std::exception& error) {
          results[t].failure = error.what();
        }
      });
    }
    connected.wait();
    abort = std::any_of(setup_errors.begin(), setup_errors.end(),
                        [](const std::exception_ptr& error) { return error != nullptr; });
    // Every thread's schedules start from this one moment.
    epoch = SteadyClock::now();
    start.count_down();
  }
  for (const std::exception_ptr& error : setup_errors) {
    if (error != nullptr) {
      std::rethrow_exception(error);  // a refused connect stays a std::system_error
    }
  }
  Result merged;
  merged.window_s = config.mode == Mode::Preload ? 0.0 : config.duration_s;
  merged.thread_cpu.reserve(results.size());
  merged.failures.reserve(results.size());
  for (ThreadResult& result : results) {
    merged.latency.merge(result.latency);
    merged.latency_from_send.merge(result.latency_from_send);
    merged.send_lag.merge(result.send_lag);
    merged.scheduled += result.scheduled;
    merged.completed += result.completed;
    merged.error_replies += result.error_replies;
    merged.connection_errors += result.connection_errors;
    merged.thread_cpu.push_back(result.cpu_fraction);
    if (!result.failure.empty()) {
      merged.failures.push_back(result.failure);
    }
  }
  return merged;
}

std::vector<std::string> invalid_reasons(const Result& result, const Config& config,
                                         const Limits& limits) {
  std::vector<std::string> reasons;
  reasons.reserve(result.failures.size() + result.thread_cpu.size() + 4);
  for (const std::string& failure : result.failures) {
    reasons.push_back("a thread stopped: " + failure);
  }
  if (result.error_replies > 0) {
    reasons.push_back(std::to_string(result.error_replies) + " error replies");
  }
  if (result.completed == 0) {
    reasons.push_back("no request completed");
  }
  if (result.unfinished() > 0) {
    reasons.push_back(std::to_string(result.unfinished()) +
                      " measured requests never completed: the server fell behind the load");
  }
  if (config.mode == Mode::Preload) {
    return reasons;
  }
  if (config.mode == Mode::Open && result.send_lag.count() > 0) {
    const double lag_p99_us = static_cast<double>(result.send_lag.at_percentile(99.0)) / 1e3;
    if (lag_p99_us > limits.max_send_lag_p99_us) {
      reasons.push_back("send lag p99 " + std::to_string(lag_p99_us) + " us is over " +
                        std::to_string(limits.max_send_lag_p99_us) + " us");
    }
  }
  for (std::size_t t = 0; t < result.thread_cpu.size(); ++t) {
    if (result.thread_cpu[t] > limits.max_thread_cpu) {
      reasons.push_back("thread " + std::to_string(t) + " used " +
                        std::to_string(std::lround(result.thread_cpu[t] * 100)) +
                        "% CPU: the load generator may be the bottleneck");
    }
  }
  return reasons;
}

}  // namespace coreshard::loadgen
