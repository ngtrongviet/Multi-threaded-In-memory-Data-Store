// Connection, driven by hand: the test plays the client on one end of a non-blocking socket pair
// and calls on_events() as epoll would. AF_UNIX stream sockets behave like TCP for everything a
// Connection does (partial reads and writes, EAGAIN, end of stream, EPIPE) without a network.
#include "server/conn.h"

#include <gtest/gtest.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "cmd/table.h"
#include "server/dispatch.h"
#include "store/striped_store.h"
#include "util/clock.h"
#include "util/fd.h"

namespace {

using coreshard::FakeClock;
using coreshard::UniqueFd;
using coreshard::server::CloseReason;
using coreshard::server::CommandEnv;
using coreshard::server::Connection;
using coreshard::server::ConnectionLimits;

constexpr std::uint32_t kIn = EPOLLIN;
constexpr std::uint32_t kOut = EPOLLOUT;

class ConnectionTest : public ::testing::Test {
 protected:
  // Creates the connection under test, with the test holding the client's end.
  Connection& open(ConnectionLimits limits = {}) {
    std::array<int, 2> ends{};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, ends.data()), 0);
    client_.reset(ends[0]);
    connection_ = std::make_unique<Connection>(
        UniqueFd(ends[1]), 1, CommandEnv{.dispatcher = dispatcher_, .clock = clock_}, limits);
    return *connection_;
  }

  // Writes all of `bytes` as the client.
  void send(std::string_view bytes) {
    while (!bytes.empty()) {
      const ssize_t n = ::send(client_.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL);
      ASSERT_GT(n, 0) << "the socket pair's buffer is full";
      bytes.remove_prefix(static_cast<std::size_t>(n));
    }
  }

  // Everything the connection has sent that the client hasn't read yet.
  std::string receive() {
    std::string bytes;
    std::array<char, 65536> chunk;
    while (true) {
      const ssize_t n = ::recv(client_.get(), chunk.data(), chunk.size(), 0);
      if (n <= 0) {
        return bytes;
      }
      bytes.append(chunk.data(), static_cast<std::size_t>(n));
    }
  }

  void store_big_value() {
    store_.lock_all().insert_or_assign("big",
                                       coreshard::store::Value{.bytes = std::string(kBig, 'x')});
  }

  static constexpr std::size_t kBig = std::size_t{1} << 20;  // larger than a socket buffer

  coreshard::cmd::CommandTable table_ = coreshard::cmd::make_command_table();
  coreshard::store::StripedStore store_{64};
  coreshard::server::LockedDispatcher dispatcher_{table_, store_};
  FakeClock clock_;
  UniqueFd client_;
  std::unique_ptr<Connection> connection_;
};

TEST_F(ConnectionTest, RepliesToACommand) {
  Connection& conn = open();
  send("*1\r\n$4\r\nPING\r\n");
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), "+PONG\r\n");
  EXPECT_EQ(conn.interest(), kIn);
  EXPECT_FALSE(conn.finished());
}

TEST_F(ConnectionTest, AcceptsInlineCommands) {
  Connection& conn = open();
  send("SET k v\r\nGET k\r\n");
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), "+OK\r\n$1\r\nv\r\n");
}

// Pipelining: one read holds many commands; the replies come back in request order.
TEST_F(ConnectionTest, RunsAPipelineInOrder) {
  Connection& conn = open();
  std::string request;
  std::string expected;
  for (int i = 1; i <= 1000; ++i) {
    request += "*2\r\n$4\r\nINCR\r\n$1\r\nn\r\n";
    expected += ':' + std::to_string(i) + "\r\n";
  }
  send(request);
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), expected);
}

// Spec edge case: a slow client. A command trickling in one byte at a time runs exactly once,
// when its last byte arrives.
TEST_F(ConnectionTest, RunsACommandOnceItIsComplete) {
  Connection& conn = open();
  const std::string_view command = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$5\r\nhello\r\n";
  for (std::size_t i = 0; i + 1 < command.size(); ++i) {
    send(command.substr(i, 1));
    conn.on_events(EPOLLIN);
    ASSERT_EQ(receive(), "") << "a reply after byte " << i;
  }
  send(command.substr(command.size() - 1));
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), "+OK\r\n");
  send("GET k\r\n");
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), "$5\r\nhello\r\n");
}

TEST_F(ConnectionTest, SkipsCommandsWithoutArguments) {
  Connection& conn = open();
  send("\r\n*0\r\n*-1\r\nPING\r\n");
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), "+PONG\r\n");
}

// Spec M1 task 1: on a protocol violation, reply -ERR Protocol error and close. Commands before
// the bad frame still run; nothing after it does.
TEST_F(ConnectionTest, ProtocolErrorRepliesThenCloses) {
  Connection& conn = open();
  send("PING\r\n*1\r\n$x\r\nPING\r\n");
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), "+PONG\r\n-ERR Protocol error: invalid bulk length\r\n");
  EXPECT_TRUE(conn.finished());
  EXPECT_EQ(conn.close_reason(), CloseReason::kProtocolError);
  EXPECT_EQ(conn.interest(), 0U);
}

// Spec edge case: data sent after QUIT is never executed.
TEST_F(ConnectionTest, QuitStopsExecutionAndClosesAfterTheReply) {
  Connection& conn = open();
  send("PING\r\nQUIT\r\nSET k v\r\n");
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), "+PONG\r\n+OK\r\n");
  EXPECT_TRUE(conn.finished());
  EXPECT_EQ(conn.close_reason(), CloseReason::kQuit);
  EXPECT_EQ(store_.lock_all().size(), 0U);  // the SET never ran
}

TEST_F(ConnectionTest, AClientThatStopsSendingStillGetsItsReplies) {
  Connection& conn = open();
  send("PING\r\n");
  ASSERT_EQ(::shutdown(client_.get(), SHUT_WR), 0);
  conn.on_events(EPOLLIN);
  EXPECT_EQ(receive(), "+PONG\r\n");
  EXPECT_TRUE(conn.finished());
  EXPECT_EQ(conn.close_reason(), CloseReason::kClientClosed);
}

// MSG_NOSIGNAL at work: writing to a connection the client closed is an error the connection
// handles, not a SIGPIPE that ends the process (this test binary included).
TEST_F(ConnectionTest, AClientThatVanishesIsAnErrorNotASignal) {
  Connection& conn = open();
  send("PING\r\n");
  client_.reset();  // closes without reading the reply
  conn.on_events(EPOLLIN | EPOLLHUP);
  EXPECT_TRUE(conn.finished());
  EXPECT_EQ(conn.close_reason(), CloseReason::kIoError);
}

// Spec M1 task 3: EPOLLOUT is wanted only while replies wait to be sent.
TEST_F(ConnectionTest, WatchesForWritabilityOnlyWhileRepliesWait) {
  Connection& conn = open();
  store_big_value();
  send("GET big\r\n");
  conn.on_events(EPOLLIN);
  EXPECT_EQ(conn.interest(), kIn | kOut);  // 1 MiB doesn't fit in the socket's buffer
  std::string reply = receive();
  for (int round = 0; round < 10'000 && (conn.interest() & kOut) != 0; ++round) {
    conn.on_events(EPOLLOUT);  // as epoll reports, once the client has made room
    reply += receive();
  }
  EXPECT_EQ(reply, "$1048576\r\n" + std::string(kBig, 'x') + "\r\n");
  EXPECT_EQ(conn.interest(), kIn);
}

// Spec edge case: a client that never reads its replies is closed when its output reaches the
// cap (64 MB in the server; 4 MiB here).
TEST_F(ConnectionTest, ClosesAClientThatNeverReads) {
  Connection& conn = open({.max_output_bytes = std::size_t{4} << 20});
  store_big_value();
  std::string request;
  for (int i = 0; i < 50; ++i) {
    request += "GET big\r\n";  // 50 MiB of replies, if they were all produced
  }
  send(request);
  conn.on_events(EPOLLIN);
  EXPECT_TRUE(conn.finished());
  EXPECT_EQ(conn.close_reason(), CloseReason::kOutputLimit);
}

TEST_F(ConnectionTest, ClosesAClientWhoseUnfinishedCommandOutgrowsTheInputLimit) {
  Connection& conn = open({.max_input_bytes = 1024});
  send("*1\r\n$100000\r\n" + std::string(2000, 'x'));  // announces 100,000 bytes, sends 2,000
  conn.on_events(EPOLLIN);
  EXPECT_TRUE(conn.finished());
  EXPECT_EQ(conn.close_reason(), CloseReason::kInputLimit);
}

// Fairness: one event reads at most the budget; level-triggered epoll reports the rest.
TEST_F(ConnectionTest, ReadsNoMoreThanItsBudgetPerEvent) {
  Connection& conn = open({.read_budget_bytes = std::size_t{64} << 10});
  constexpr std::size_t kPings = 15'000;  // 90,000 bytes of "PING\r\n"
  std::string request;
  for (std::size_t i = 0; i < kPings; ++i) {
    request += "PING\r\n";
  }
  send(request);
  conn.on_events(EPOLLIN);
  const std::string first = receive();
  EXPECT_GT(first.size(), 0U);
  EXPECT_LT(first.size(), kPings * 7);  // "+PONG\r\n" is 7 bytes
  EXPECT_EQ(conn.interest(), kIn);
  conn.on_events(EPOLLIN);
  EXPECT_EQ(first.size() + receive().size(), kPings * 7);
}

}  // namespace
