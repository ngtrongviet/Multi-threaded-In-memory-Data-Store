// EventLoop over real TCP on 127.0.0.1, in one thread: the test acts as the clients and calls
// run_once() between their steps, so every interleaving is deterministic.
#include "server/loop.h"

#include <gtest/gtest.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "cmd/table.h"
#include "store/store.h"
#include "util/fd.h"

namespace {

using coreshard::UniqueFd;
using coreshard::server::EventLoop;

// A blocking TCP client. connect() succeeds as soon as the kernel has queued the connection in
// the listen backlog, before the loop accepts it.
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

void send_all(const UniqueFd& client, std::string_view bytes) {
  while (!bytes.empty()) {
    const ssize_t n = ::send(client.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL);
    ASSERT_GT(n, 0);
    bytes.remove_prefix(static_cast<std::size_t>(n));
  }
}

// Runs the loop until `done()` holds, for at most about two seconds.
template <typename Done>
bool run_until(EventLoop& loop, Done done) {
  for (int round = 0; round < 200; ++round) {
    if (done()) {
      return true;
    }
    loop.run_once(10);
  }
  return done();
}

// Sends `request`, then runs the loop until `reply_size` bytes have come back.
std::string exchange(EventLoop& loop, const UniqueFd& client, std::string_view request,
                     std::size_t reply_size) {
  send_all(client, request);
  std::string reply;
  run_until(loop, [&] {
    std::array<char, 4096> chunk;
    while (true) {
      const ssize_t n = ::recv(client.get(), chunk.data(), chunk.size(), MSG_DONTWAIT);
      if (n <= 0) {
        break;
      }
      reply.append(chunk.data(), static_cast<std::size_t>(n));
    }
    return reply.size() >= reply_size;
  });
  return reply;
}

bool stop_signals_blocked() {
  sigset_t current;
  EXPECT_EQ(::pthread_sigmask(SIG_BLOCK, nullptr, &current), 0);
  return sigismember(&current, SIGINT) == 1 && sigismember(&current, SIGTERM) == 1;
}

class EventLoopTest : public ::testing::Test {
 protected:
  coreshard::cmd::CommandTable table_ = coreshard::cmd::make_command_table();
  coreshard::store::Store store_;
};

TEST_F(EventLoopTest, ServesATcpClient) {
  EventLoop loop(table_, store_, 0);
  EXPECT_NE(loop.port(), 0);
  const UniqueFd client = connect_to(loop.port());
  EXPECT_EQ(exchange(loop, client, "PING\r\n", 7), "+PONG\r\n");
  EXPECT_EQ(exchange(loop, client, "SET k v\r\nGET k\r\n", 12), "+OK\r\n$1\r\nv\r\n");
  EXPECT_EQ(loop.connection_count(), 1U);
}

TEST_F(EventLoopTest, KeepsClientsApart) {
  EventLoop loop(table_, store_, 0);
  std::vector<UniqueFd> clients;
  clients.reserve(20);
  for (int i = 0; i < 20; ++i) {
    clients.push_back(connect_to(loop.port()));
  }
  for (std::size_t i = 0; i < clients.size(); ++i) {
    const std::string expected = ':' + std::to_string(i + 1) + "\r\n";
    EXPECT_EQ(exchange(loop, clients[i], "INCR n\r\n", expected.size()), expected);
  }
  EXPECT_EQ(loop.connection_count(), 20U);
}

TEST_F(EventLoopTest, ClosesTheConnectionWhenTheClientCloses) {
  EventLoop loop(table_, store_, 0);
  UniqueFd client = connect_to(loop.port());
  EXPECT_EQ(exchange(loop, client, "PING\r\n", 7), "+PONG\r\n");
  client.reset();
  EXPECT_TRUE(run_until(loop, [&] { return loop.connection_count() == 0; }));
}

TEST_F(EventLoopTest, QuitEndsTheConnection) {
  EventLoop loop(table_, store_, 0);
  const UniqueFd client = connect_to(loop.port());
  EXPECT_EQ(exchange(loop, client, "QUIT\r\n", 5), "+OK\r\n");
  EXPECT_TRUE(run_until(loop, [&] { return loop.connection_count() == 0; }));
  std::array<char, 1> byte{};
  EXPECT_EQ(::recv(client.get(), byte.data(), byte.size(), 0), 0);  // end of stream
}

// Spec integration case, at the unit level: a client that disconnects mid-pipeline leaves the
// server serving everyone else.
TEST_F(EventLoopTest, SurvivesAClientThatLeavesMidPipeline) {
  EventLoop loop(table_, store_, 0);
  UniqueFd leaver = connect_to(loop.port());
  std::string pipeline;
  for (int i = 0; i < 1000; ++i) {
    pipeline += "INCR n\r\n";
  }
  send_all(leaver, pipeline);
  leaver.reset();  // gone before reading a single reply
  EXPECT_TRUE(run_until(loop, [&] { return loop.connection_count() == 0; }));
  const UniqueFd other = connect_to(loop.port());
  EXPECT_EQ(exchange(loop, other, "PING\r\n", 7), "+PONG\r\n");
}

// Spec M1 task 4: shut down cleanly on SIGINT/SIGTERM via signalfd.
TEST_F(EventLoopTest, StopsOnSigtermOrSigint) {
  for (const int number : {SIGTERM, SIGINT}) {
    EventLoop loop(table_, store_, 0);
    ASSERT_EQ(::raise(number), 0);  // blocked, so it waits for the loop's signalfd
    EXPECT_EQ(loop.run(), number);
  }
}

TEST_F(EventLoopTest, BlocksStopSignalsOnlyWhileItExists) {
  EXPECT_FALSE(stop_signals_blocked());
  {
    const EventLoop loop(table_, store_, 0);
    EXPECT_TRUE(stop_signals_blocked());
  }
  EXPECT_FALSE(stop_signals_blocked());
}

TEST_F(EventLoopTest, ReportsAPortThatIsTaken) {
  {
    const EventLoop first(table_, store_, 0);
    try {
      const EventLoop second(table_, store_, first.port());
      ADD_FAILURE() << "a second loop listened on port " << first.port();
    } catch (const std::system_error& e) {
      EXPECT_EQ(e.code(), std::errc::address_in_use);
      EXPECT_NE(std::string(e.what()).find("bind 127.0.0.1:"), std::string::npos) << e.what();
    }
  }
  // The failed constructor undid its own blocking; the first loop's destructor undid the rest.
  EXPECT_FALSE(stop_signals_blocked());
}

// Restores RLIMIT_NOFILE when the test ends, however it ends.
class FileLimitGuard {
 public:
  FileLimitGuard() { EXPECT_EQ(::getrlimit(RLIMIT_NOFILE, &original_), 0); }
  ~FileLimitGuard() { ::setrlimit(RLIMIT_NOFILE, &original_); }
  FileLimitGuard(const FileLimitGuard&) = delete;
  FileLimitGuard& operator=(const FileLimitGuard&) = delete;
  FileLimitGuard(FileLimitGuard&&) = delete;
  FileLimitGuard& operator=(FileLimitGuard&&) = delete;

  // Lets the process open exactly one more descriptor.
  void allow_one_more() const {
    const int lowest_free = ::dup(STDIN_FILENO);
    ASSERT_GE(lowest_free, 0);
    ::close(lowest_free);
    rlimit lowered = original_;
    lowered.rlim_cur = static_cast<rlim_t>(lowest_free) + 1;
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &lowered), 0);
  }

 private:
  rlimit original_{};
};

// Out of descriptors, accept4() fails with EMFILE while the client waits in the backlog. With
// level-triggered epoll the loop must stop watching the listener, or it would wake up for it in a
// busy loop; once a connection closes, it accepts again.
TEST_F(EventLoopTest, PausesAcceptingWhileOutOfFileDescriptors) {
  EventLoop loop(table_, store_, 0);
  UniqueFd first = connect_to(loop.port());
  const UniqueFd second = connect_to(loop.port());  // both wait in the backlog
  {
    const FileLimitGuard limit;
    limit.allow_one_more();  // room for `first`'s server-side socket, none for `second`'s
    EXPECT_TRUE(run_until(loop, [&] { return !loop.accepting(); }));
    EXPECT_EQ(loop.connection_count(), 1U);
    first.reset();  // the loop sees the client leave, closes its socket, and resumes
    EXPECT_TRUE(run_until(loop, [&] { return loop.accepting() && loop.connection_count() == 1; }));
  }
  EXPECT_EQ(exchange(loop, second, "PING\r\n", 7), "+PONG\r\n");
}

}  // namespace
