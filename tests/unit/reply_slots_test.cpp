// A connection's reply slots (spec M4 task 5, invariant 3): replies leave in request order
// whatever order other shards answer in. A scripted dispatcher stands in for the shards, so each
// test decides exactly when each part arrives.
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
#include <vector>

#include "cmd/router.h"
#include "cmd/table.h"
#include "resp/writer.h"
#include "server/conn.h"
#include "server/dispatch.h"
#include "util/buffer.h"
#include "util/clock.h"
#include "util/fd.h"

namespace {

using coreshard::Buffer;
using coreshard::Clock;
using coreshard::FakeClock;
using coreshard::UniqueFd;
using coreshard::cmd::Args;
using coreshard::cmd::Gather;
using coreshard::server::CloseReason;
using coreshard::server::CommandEnv;
using coreshard::server::Connection;
using coreshard::server::ConnectionLimits;

// ECHO-like at once: "NOW x" replies x. "LATER" opens a slot of one part; "SUM n" opens a slot of
// n parts gathered by kSum. "QUIT" replies +OK and asks to close. The test completes the slots.
class ScriptedDispatcher final : public coreshard::server::Dispatcher {
 public:
  bool command(Connection& conn, Args args, const Clock& /*clock*/, Buffer& out) override {
    if (args[0] == "LATER") {
      slots.push_back(conn.open_slot(1, Gather::kNone, 4, {}));
    } else if (args[0] == "SUM") {
      const auto parts = static_cast<std::uint16_t>(std::stoi(std::string(args[1])));
      slots.push_back(conn.open_slot(parts, Gather::kSum, 4, {}));
    } else if (args[0] == "QUIT") {
      coreshard::resp::write_ok(out);
      return true;
    } else {
      ++ran_now;
      coreshard::resp::write_simple(out, args.size() > 1 ? args[1] : args[0]);
    }
    return false;
  }

  std::vector<std::uint32_t> slots;  // in the order they were opened
  int ran_now = 0;
};

class ReplySlotsTest : public ::testing::Test {
 protected:
  ReplySlotsTest() { open({}); }

  void open(ConnectionLimits limits) {
    std::array<int, 2> ends{};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, ends.data()), 0);
    client_.reset(ends[0]);
    conn_ = std::make_unique<Connection>(
        UniqueFd(ends[1]), 7, CommandEnv{.dispatcher = dispatcher_, .clock = clock_}, limits);
  }

  // Sends `request` as the client, lets the connection read it, and returns what came back.
  std::string exchange(std::string_view request) {
    EXPECT_EQ(::send(client_.get(), request.data(), request.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(request.size()));
    conn_->on_events(EPOLLIN);
    return receive();
  }

  // Delivers a part as a Response would, then lets the connection send, as the loop does.
  std::string deliver(std::uint32_t slot, std::uint16_t part, std::string_view reply) {
    conn_->deliver({.conn_id = 7, .slot = slot, .part = part}, reply);
    conn_->on_events(0);
    return receive();
  }

  std::string receive() {
    std::string bytes;
    std::array<char, 4096> chunk;
    ssize_t n = 0;
    while ((n = ::recv(client_.get(), chunk.data(), chunk.size(), MSG_DONTWAIT)) > 0) {
      bytes.append(chunk.data(), static_cast<std::size_t>(n));
    }
    return bytes;
  }

  ScriptedDispatcher dispatcher_;
  FakeClock clock_;
  UniqueFd client_;
  std::unique_ptr<Connection> conn_;
};

// Invariant 3: a reply ready at once still waits behind every slot opened before it, and a slot
// completed early waits behind earlier ones that are still missing.
TEST_F(ReplySlotsTest, RepliesLeaveInRequestOrderWhateverOrderSlotsComplete) {
  EXPECT_EQ(exchange("NOW a\r\nLATER\r\nNOW b\r\nLATER\r\nNOW c\r\n"), "+a\r\n");
  ASSERT_EQ(dispatcher_.slots.size(), 2U);
  EXPECT_EQ(conn_->pending_slots(), 4U);  // LATER, b, LATER, c
  EXPECT_EQ(deliver(dispatcher_.slots[1], 0, "+second\r\n"), "") << "behind the first LATER";
  EXPECT_EQ(deliver(dispatcher_.slots[0], 0, "+first\r\n"), "+first\r\n+b\r\n+second\r\n+c\r\n");
  EXPECT_EQ(conn_->pending_slots(), 0U);
  EXPECT_EQ(exchange("NOW d\r\n"), "+d\r\n") << "back to the direct path";
}

// A split command's parts arrive in any order; the slot is ready once the last one is in.
TEST_F(ReplySlotsTest, AGatherSlotWaitsForAllItsParts) {
  EXPECT_EQ(exchange("SUM 3\r\nNOW after\r\n"), "");
  const std::uint32_t slot = dispatcher_.slots.at(0);
  EXPECT_EQ(deliver(slot, 2, ":5\r\n"), "");
  EXPECT_EQ(deliver(slot, 0, ":1\r\n"), "");
  EXPECT_EQ(deliver(slot, 3, ":10\r\n"), ":16\r\n+after\r\n");
}

// QUIT's +OK comes after the replies before it, and the connection closes only after it went out.
// Whatever followed QUIT never runs.
TEST_F(ReplySlotsTest, QuitWaitsForEarlierReplies) {
  EXPECT_EQ(exchange("LATER\r\nQUIT\r\nNOW never\r\n"), "");
  EXPECT_FALSE(conn_->finished()) << "a reply is still owed";
  EXPECT_EQ(conn_->close_reason(), CloseReason::kQuit);
  EXPECT_EQ(deliver(dispatcher_.slots.at(0), 0, "+late\r\n"), "+late\r\n+OK\r\n");
  EXPECT_TRUE(conn_->finished());
  EXPECT_EQ(dispatcher_.ran_now, 0);
}

TEST_F(ReplySlotsTest, AProtocolErrorTakesItsTurnToo) {
  EXPECT_EQ(exchange("LATER\r\n*1\r\n$x\r\n"), "");
  EXPECT_FALSE(conn_->finished());
  const std::string replies = deliver(dispatcher_.slots.at(0), 0, "+late\r\n");
  EXPECT_TRUE(replies.starts_with("+late\r\n-ERR Protocol error")) << replies;
  EXPECT_TRUE(conn_->finished());
}

// A client that sends commands and then shuts down its side still gets the replies already owed.
TEST_F(ReplySlotsTest, AClientThatClosesItsSideStillGetsWhatItIsOwed) {
  EXPECT_EQ(exchange("LATER\r\n"), "");
  ::shutdown(client_.get(), SHUT_WR);
  conn_->on_events(EPOLLIN);
  EXPECT_EQ(conn_->close_reason(), CloseReason::kClientClosed);
  EXPECT_FALSE(conn_->finished());
  EXPECT_EQ(deliver(dispatcher_.slots.at(0), 0, "+late\r\n"), "+late\r\n");
  EXPECT_TRUE(conn_->finished());
}

// Late or unknown parts are harmless: a slot that is already complete, or one the connection
// never opened, changes nothing.
TEST_F(ReplySlotsTest, IgnoresPartsForSlotsItDoesntHave) {
  EXPECT_EQ(exchange("LATER\r\n"), "");
  const std::uint32_t slot = dispatcher_.slots.at(0);
  EXPECT_EQ(deliver(slot + 1, 0, "+stray\r\n"), "");
  EXPECT_EQ(deliver(slot, 0, "+mine\r\n"), "+mine\r\n");
  EXPECT_EQ(deliver(slot, 0, "+again\r\n"), "") << "the slot has already left";
}

// The 64 MiB output cap (spec §7) also applies to replies that come back from other shards: they
// join the output when their slot completes, not when their command runs. A client that reads
// nothing is closed there, as it would be on the direct path.
TEST_F(ReplySlotsTest, TheOutputCapAppliesToRepliesFromOtherShards) {
  open({.max_output_bytes = std::size_t{1} << 20});
  EXPECT_EQ(exchange("LATER\r\nLATER\r\nLATER\r\n"), "");
  const std::string big = "$8388608\r\n" + std::string(std::size_t{8} << 20, 'x') + "\r\n";
  conn_->deliver({.conn_id = 7, .slot = dispatcher_.slots.at(0), .part = 0}, big);
  EXPECT_FALSE(conn_->finished()) << "the first reply is let in, however big";
  conn_->deliver({.conn_id = 7, .slot = dispatcher_.slots.at(1), .part = 0}, "+next\r\n");
  EXPECT_TRUE(conn_->finished()) << "8 MiB waiting that the kernel can't take: not reading";
  EXPECT_EQ(conn_->close_reason(), CloseReason::kOutputLimit);
  conn_->deliver({.conn_id = 7, .slot = dispatcher_.slots.at(2), .part = 0}, "+late\r\n");
  EXPECT_EQ(conn_->pending_slots(), 0U) << "dropped with the connection";
}

// Back-pressure (invariant 5): with may_read false the connection reads nothing, so the kernel's
// buffer fills and TCP slows the client down; replies still go out.
TEST_F(ReplySlotsTest, ReadsNothingWhileReadingIsPaused) {
  EXPECT_EQ(exchange("LATER\r\n"), "");
  const std::string request = "NOW x\r\n";
  ASSERT_EQ(::send(client_.get(), request.data(), request.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(request.size()));
  conn_->on_events(EPOLLIN, /*may_read=*/false);
  EXPECT_EQ(dispatcher_.ran_now, 0);
  conn_->deliver({.conn_id = 7, .slot = dispatcher_.slots.at(0), .part = 0}, "+late\r\n");
  conn_->on_events(0, /*may_read=*/false);
  EXPECT_EQ(receive(), "+late\r\n");
  conn_->on_events(EPOLLIN);
  EXPECT_EQ(receive(), "+x\r\n");
}

}  // namespace
