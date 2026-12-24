// Server: N event-loop threads behind one port (spec M3), tested over real TCP with blocking
// clients on the test's own thread.
#include "server/server.h"

#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "cmd/table.h"
#include "server/options.h"
#include "util/fd.h"

namespace {

using coreshard::UniqueFd;
using coreshard::server::Mode;
using coreshard::server::Server;
using coreshard::server::ServerConfig;

UniqueFd connect_to(std::uint16_t port) {
  UniqueFd client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
    ADD_FAILURE() << "connect: " << std::generic_category().message(errno);
  }
  return client;
}

// Sends `request` and blocks until exactly `reply_size` bytes have come back.
std::string exchange(const UniqueFd& client, std::string_view request, std::size_t reply_size) {
  while (!request.empty()) {
    const ssize_t n = ::send(client.get(), request.data(), request.size(), MSG_NOSIGNAL);
    if (n <= 0) {
      ADD_FAILURE() << "send: " << std::generic_category().message(errno);
      return {};
    }
    request.remove_prefix(static_cast<std::size_t>(n));
  }
  std::string reply(reply_size, '\0');
  std::size_t got = 0;
  while (got < reply_size) {
    const ssize_t n = ::recv(client.get(), reply.data() + got, reply_size - got, 0);
    if (n <= 0) {
      ADD_FAILURE() << "the server closed the connection after " << got << " bytes";
      break;
    }
    got += static_cast<std::size_t>(n);
  }
  reply.resize(got);
  return reply;
}

// Sends `request` and returns one reply line, CRLF included.
std::string ask(const UniqueFd& client, std::string_view request) {
  if (::send(client.get(), request.data(), request.size(), MSG_NOSIGNAL) !=
      static_cast<ssize_t>(request.size())) {
    ADD_FAILURE() << "send: " << std::generic_category().message(errno);
    return {};
  }
  std::string line;
  char c = 0;
  while (!line.ends_with("\r\n")) {
    if (::recv(client.get(), &c, 1, 0) != 1) {
      ADD_FAILURE() << "the server closed the connection after " << line.size() << " bytes";
      break;
    }
    line += c;
  }
  return line;
}

bool stop_signals_blocked() {
  sigset_t current;
  EXPECT_EQ(::pthread_sigmask(SIG_BLOCK, nullptr, &current), 0);
  return sigismember(&current, SIGINT) == 1 && sigismember(&current, SIGTERM) == 1;
}

// The lowest CPU this process may run on: CPU 0 is not always one of them (taskset, containers).
int first_allowed_cpu() {
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  EXPECT_EQ(::sched_getaffinity(0, sizeof allowed, &allowed), 0);
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &allowed)) {
      return cpu;
    }
  }
  ADD_FAILURE() << "no CPU is allowed";
  return 0;
}

class ServerTest : public ::testing::Test {
 protected:
  coreshard::cmd::CommandTable table_ = coreshard::cmd::make_command_table();
};

class ServerModeTest : public ServerTest, public ::testing::WithParamInterface<Mode> {};

INSTANTIATE_TEST_SUITE_P(Modes, ServerModeTest,
                         ::testing::Values(Mode::kLocked, Mode::kSharedNothing),
                         [](const auto& info) {
                           return std::string(coreshard::server::mode_name(info.param));
                         });

// Spec M3 task 1: the kernel spreads new connections over the threads' listening sockets, and
// every thread serves every key: in locked mode from the one striped store, in sn mode by asking
// the shard that owns it.
TEST_P(ServerModeTest, ThreadsShareTheKeysAndTheConnections) {
  constexpr std::size_t kClients = 32;
  Server server(table_, {.mode = GetParam(), .port = 0, .threads = 4});
  server.start();
  std::vector<UniqueFd> clients;
  for (std::size_t i = 0; i < kClients; ++i) {
    clients.push_back(connect_to(server.port()));
    // In turn, so the counter's replies are 1, 2, 3...: one keyspace whichever thread serves.
    const std::string expected = ':' + std::to_string(i + 1) + "\r\n";
    EXPECT_EQ(exchange(clients.back(), "INCR n\r\n", expected.size()), expected);
  }
  server.stop();

  const std::vector<std::size_t> counts = server.connection_counts();
  ASSERT_EQ(counts.size(), 4U);
  EXPECT_EQ(std::accumulate(counts.begin(), counts.end(), std::size_t{0}), kClients);
  // SO_REUSEPORT picks a socket by a hash of each connection's addresses and ports. All 32 on one
  // thread would mean the sockets were not sharing the port: the odds otherwise are 4 in 4^32.
  EXPECT_GE(std::ranges::count_if(counts, [](std::size_t c) { return c > 0; }), 2) << counts[0];
}

// Spec M5 task 6, in both modes: keys whose time is up leave without anyone reading them, so
// DBSIZE drops by itself. The client sends nothing while they expire: each loop must wake up for
// its own deadlines.
TEST_P(ServerModeTest, KeysExpireWithoutBeingRead) {
  constexpr int kShortLived = 200;
  // DBSIZE holds every stripe: 4 x 16 = 64, within TSan's limit (ServerConfig).
  Server server(table_, {.mode = GetParam(), .port = 0, .threads = 4, .stripes_per_thread = 16});
  server.start();
  const UniqueFd client = connect_to(server.port());
  std::string request;
  std::string replies;
  for (int i = 0; i < kShortLived; ++i) {
    request += "SET short:" + std::to_string(i) + " v PX 50\r\n";
    replies += "+OK\r\n";
  }
  request += "SET long v\r\n";
  replies += "+OK\r\n";
  ASSERT_EQ(exchange(client, request, replies.size()), replies);
  EXPECT_EQ(ask(client, "DBSIZE\r\n"), ":201\r\n");
  std::this_thread::sleep_for(std::chrono::milliseconds(400));  // at most 50 + 100 ms needed
  EXPECT_EQ(ask(client, "DBSIZE\r\n"), ":1\r\n");
  EXPECT_EQ(ask(client, "GET long\r\n"), "$1\r\n");
}

// Spec M1 task 4, now for the whole server: SIGINT or SIGTERM sent to the process (as `kill`
// sends them) ends wait_for_stop_signal(). Every thread blocks them, so none dies of it.
TEST_F(ServerTest, StopsOnSigtermOrSigint) {
  for (const int number : {SIGTERM, SIGINT}) {
    Server server(table_, {.port = 0, .threads = 2});
    server.start();
    ASSERT_EQ(::kill(::getpid(), number), 0);
    EXPECT_EQ(server.wait_for_stop_signal(), number);
  }
}

TEST_F(ServerTest, BlocksStopSignalsOnlyWhileItExists) {
  EXPECT_FALSE(stop_signals_blocked());
  {
    Server server(table_, {.port = 0, .threads = 2});
    server.start();
    EXPECT_TRUE(stop_signals_blocked());
  }
  EXPECT_FALSE(stop_signals_blocked());
}

TEST_F(ServerTest, ReportsAPortThatIsTaken) {
  {
    const Server first(table_, {.port = 0, .threads = 2});
    try {
      const Server second(table_, {.port = first.port(), .threads = 2});
      ADD_FAILURE() << "a second server listened on port " << first.port();
    } catch (const std::system_error& e) {
      EXPECT_EQ(e.code(), std::errc::address_in_use);
      EXPECT_NE(std::string(e.what()).find("bind 127.0.0.1:"), std::string::npos) << e.what();
    }
  }
  // The failed constructor undid its own blocking; the first server's destructor undid the rest.
  EXPECT_FALSE(stop_signals_blocked());
}

// Spec M3 task 2.
TEST_F(ServerTest, PinsEachThreadToItsCpu) {
  const int cpu = first_allowed_cpu();
  Server server(table_, {.port = 0, .threads = 2, .cpus = {cpu, cpu}});
  server.start();
  EXPECT_EQ(server.cpus_of(0), std::vector<int>{cpu});
  EXPECT_EQ(server.cpus_of(1), std::vector<int>{cpu});
  const UniqueFd client = connect_to(server.port());
  EXPECT_EQ(exchange(client, "PING\r\n", 7), "+PONG\r\n");
}

TEST_F(ServerTest, ThreadsRunAnywhereWithoutCpus) {
  Server server(table_, {.port = 0, .threads = 1});
  server.start();
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  ASSERT_EQ(::sched_getaffinity(0, sizeof allowed, &allowed), 0);
  EXPECT_EQ(server.cpus_of(0).size(), static_cast<std::size_t>(CPU_COUNT(&allowed)));
}

// A CPU the machine doesn't have: start() reports which thread and CPU, and the threads it did
// start stop when the server is destroyed (the test would hang otherwise).
TEST_F(ServerTest, ReportsACpuItCannotPinTo) {
  Server server(table_, {.port = 0, .threads = 2, .cpus = {CPU_SETSIZE - 1, 0}});
  try {
    server.start();
    ADD_FAILURE() << "pinned a thread to CPU " << CPU_SETSIZE - 1;
  } catch (const std::system_error& e) {
    EXPECT_EQ(e.code(), std::errc::invalid_argument);
    const std::string expected = "pin thread 0 to CPU " + std::to_string(CPU_SETSIZE - 1);
    EXPECT_NE(std::string(e.what()).find(expected), std::string::npos) << e.what();
  }
}

TEST_F(ServerTest, RejectsCpusThatDontMatchTheThreads) {
  EXPECT_THROW(Server(table_, {.port = 0, .threads = 2, .cpus = {0}}), std::invalid_argument);
  EXPECT_THROW(Server(table_, {.port = 0, .threads = 1, .cpus = {-1}}), std::invalid_argument);
  EXPECT_THROW(Server(table_, {.port = 0, .threads = 0}), std::invalid_argument);
  EXPECT_THROW(Server(table_, {.port = 0, .threads = 1, .stripes_per_thread = 0}),
               std::invalid_argument);
  EXPECT_FALSE(stop_signals_blocked());
}

TEST_F(ServerTest, StopCanBeCalledTwice) {
  Server server(table_, {.port = 0, .threads = 2});
  server.start();
  server.stop();
  server.stop();
  EXPECT_EQ(server.connection_counts(), (std::vector<std::size_t>{0, 0}));
}

}  // namespace
