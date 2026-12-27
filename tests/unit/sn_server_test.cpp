// sn mode end to end (spec M4): real servers on real sockets, 1, 2 and 4 shards. The reference
// for every reply is the same command stream run in locked mode on one thread, whose replies M2's
// difftest checks against Redis. Streams mix single-key commands, multi-key commands that split
// across shards, whole-keyspace commands and errors.
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "cmd/table.h"
#include "server/options.h"
#include "server/server.h"
#include "util/fd.h"

namespace {

using coreshard::UniqueFd;
using coreshard::server::Mode;
using coreshard::server::Server;
using coreshard::server::ServerConfig;

// The last command of every stream; its reply marks the end of the stream's replies.
constexpr std::string_view kEnd = "*2\r\n$4\r\nECHO\r\n$9\r\n<<end>>!!\r\n";
constexpr std::string_view kEndReply = "$9\r\n<<end>>!!\r\n";

// A command in RESP, as clients send it.
std::string resp(const std::vector<std::string>& args) {
  std::string out = "*" + std::to_string(args.size()) + "\r\n";
  for (const std::string& arg : args) {
    out += '$';
    out += std::to_string(arg.size());
    out += "\r\n";
    out += arg;
    out += "\r\n";
  }
  return out;
}

// A deterministic stream of `count` commands over 64 keys named after `prefix`. Streams with
// different prefixes touch different keys, so they can run at once and each one's replies still
// don't depend on the others (as in the difftest's concurrent mode). `whole_keyspace` adds DBSIZE
// and FLUSHALL, which only a stream that runs alone can use. No TTL or PTTL: their replies depend
// on when they run.
std::string workload(std::uint32_t seed, const std::string& prefix, int count,
                     bool whole_keyspace) {
  std::mt19937 rng(seed);
  const auto pick = [&rng](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  const auto key = [&] { return prefix + "k" + std::to_string(pick(64)); };
  // name, then `n` keys, each followed by a value if `with_values`.
  const auto with_keys = [&](std::string name, int n, bool with_values) {
    std::vector<std::string> args{std::move(name)};
    for (int i = 0; i < n; ++i) {
      args.push_back(key());
      if (with_values) {
        args.push_back(std::to_string(pick(100)));
      }
    }
    return resp(args);
  };
  std::string stream;
  for (int i = 0; i < count; ++i) {
    const int roll = pick(100);
    if (roll < 15) {
      stream += resp({"SET", key(), "v" + std::to_string(pick(1000))});
    } else if (roll < 30) {
      stream += resp({"GET", key()});
    } else if (roll < 42) {
      stream += with_keys("MGET", 1 + pick(6), false);
    } else if (roll < 50) {
      stream += with_keys("MSET", 1 + pick(4), true);
    } else if (roll < 58) {
      stream += with_keys("DEL", 1 + pick(4), false);
    } else if (roll < 66) {
      stream += with_keys("EXISTS", 1 + pick(4), false);
    } else if (roll < 74) {
      stream += resp({"INCR", key()});  // an error reply when the value isn't an integer
    } else if (roll < 80) {
      stream += resp({"APPEND", key(), "x"});
    } else if (roll < 85) {
      stream += resp({"STRLEN", key()});
    } else if (roll < 88) {
      stream += resp({"EXPIRE", key(), "100000"});
    } else if (roll < 91) {
      stream += resp({"PERSIST", key()});
    } else if (roll < 93) {
      stream += resp({"PING"});
    } else if (roll < 95) {
      stream += resp({"MSET", key(), "1", key()});  // unpaired: an error, and nothing is set
    } else if (roll < 97) {
      stream += resp({"GET"});  // wrong number of arguments
    } else if (whole_keyspace && roll < 99) {
      stream += resp({"DBSIZE"});
    } else if (whole_keyspace && pick(4) == 0) {
      stream += resp({"FLUSHALL"});
    } else {
      stream += resp({"EXISTS", key()});
    }
  }
  return stream;
}

UniqueFd connect_to(std::uint16_t port) {
  UniqueFd client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
    ADD_FAILURE() << "connect: " << std::generic_category().message(errno);
  }
  // A server that deadlocked would otherwise hang the test until ctest's timeout.
  const timeval timeout{.tv_sec = 60, .tv_usec = 0};
  ::setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
  return client;
}

// Sends the whole stream at once (the server must keep reading while its replies pile up), then
// reads until the end marker's reply. Returns the replies, without the marker's.
std::string run_stream(std::uint16_t port, std::string_view stream) {
  const UniqueFd client = connect_to(port);
  std::string request(stream);
  request += kEnd;
  std::string_view rest = request;
  while (!rest.empty()) {
    const ssize_t n = ::send(client.get(), rest.data(), rest.size(), MSG_NOSIGNAL);
    if (n <= 0) {
      ADD_FAILURE() << "send: " << std::generic_category().message(errno);
      return {};
    }
    rest.remove_prefix(static_cast<std::size_t>(n));
  }
  std::string replies;
  std::array<char, 65536> chunk;
  while (!replies.ends_with(kEndReply)) {
    const ssize_t n = ::recv(client.get(), chunk.data(), chunk.size(), 0);
    if (n <= 0) {
      ADD_FAILURE() << "no end marker after " << replies.size() << " bytes of replies";
      return replies;
    }
    replies.append(chunk.data(), static_cast<std::size_t>(n));
  }
  replies.resize(replies.size() - kEndReply.size());
  return replies;
}

// Runs every stream on its own connection, all at once, and returns each one's replies.
std::vector<std::string> run_streams(const ServerConfig& config,
                                     const std::vector<std::string>& streams) {
  const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
  Server server(table, config);
  server.start();
  std::vector<std::string> replies(streams.size());
  {
    std::vector<std::jthread> clients;
    clients.reserve(streams.size());
    for (std::size_t i = 0; i < streams.size(); ++i) {
      clients.emplace_back([&, i] { replies[i] = run_stream(server.port(), streams[i]); });
    }
  }
  server.stop();
  return replies;
}

// Replies shown on one line, with the line ends visible.
std::string escaped(std::string_view bytes) {
  std::string out;
  for (const char c : bytes) {
    out += c == '\r' ? std::string("\\r") : c == '\n' ? std::string("\\n") : std::string(1, c);
  }
  return out;
}

// Compares replies stream by stream. EXPECT_EQ on megabytes of them would print both in full and
// diff them line by line, which takes gigabytes: this names the first byte that differs instead.
void expect_same(const std::vector<std::string>& actual, const std::vector<std::string>& expected) {
  ASSERT_EQ(actual.size(), expected.size());
  for (std::size_t i = 0; i < actual.size(); ++i) {
    const auto [got, want] = std::ranges::mismatch(actual[i], expected[i]);
    if (got == actual[i].end() && want == expected[i].end()) {
      continue;
    }
    const auto at = static_cast<std::size_t>(got - actual[i].begin());
    const std::size_t from = at < 40 ? 0 : at - 40;
    ADD_FAILURE() << "stream " << i << ": the replies differ at byte " << at << " of "
                  << expected[i].size() << "\n  got:      ..."
                  << escaped(std::string_view(actual[i]).substr(from, 120)) << "\n  expected: ..."
                  << escaped(std::string_view(expected[i]).substr(from, 120));
  }
}

const ServerConfig kReference{.mode = Mode::kLocked, .port = 0, .threads = 1};

ServerConfig sharded(std::size_t shards) {
  return {.mode = Mode::kSharedNothing, .port = 0, .threads = shards};
}

class SnServerTest : public ::testing::TestWithParam<std::size_t> {};

INSTANTIATE_TEST_SUITE_P(Shards, SnServerTest, ::testing::Values(1, 2, 4),
                         [](const auto& info) { return std::to_string(info.param) + "shards"; });

// Routing, scatter-gather, whole-keyspace commands and errors, on one connection: every byte
// must equal locked mode's.
TEST_P(SnServerTest, OneStreamGetsLockedModesRepliesByteForByte) {
  for (std::uint32_t seed = 1; seed <= 3; ++seed) {
    const std::vector<std::string> streams{workload(seed, "", 3000, /*whole_keyspace=*/true)};
    const std::vector<std::string> expected = run_streams(kReference, streams);
    const std::vector<std::string> actual = run_streams(sharded(GetParam()), streams);
    ASSERT_FALSE(expected[0].empty());
    SCOPED_TRACE("seed " + std::to_string(seed));
    expect_same(actual, expected);
  }
}

// Eight connections at once, spread by SO_REUSEPORT over the shards, each with its own keys.
TEST_P(SnServerTest, ConcurrentStreamsEachGetLockedModesReplies) {
  std::vector<std::string> streams;
  for (std::uint32_t i = 0; i < 8; ++i) {
    streams.push_back(workload(100 + i, "c" + std::to_string(i) + ":", 2000, false));
  }
  expect_same(run_streams(sharded(GetParam()), streams), run_streams(kReference, streams));
}

// Invariant 3, as the spec words the test: 10,000 pipelined commands on one connection, SETs of
// keys on every shard and later GETs of them. The replies arrive in order and match.
TEST_P(SnServerTest, TenThousandPipelinedCommandsReplyInOrder) {
  std::string stream;
  std::string expected;
  for (int i = 0; i < 5000; ++i) {
    stream += resp({"SET", "k_" + std::to_string(i), std::to_string(i)});
    expected += "+OK\r\n";
  }
  for (int i = 4999; i >= 0; --i) {
    const std::string value = std::to_string(i);
    stream += resp({"GET", "k_" + std::to_string(i)});
    expected += "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
  }
  expect_same(run_streams(sharded(GetParam()), {stream}), {expected});
}

// Invariant 5: rings of 2 messages and a pause after 4 waiting ones put every message through the
// overflow lists and make the shards stop and restart reading all the time. Nothing may hang, and
// every reply must still be right.
TEST(SnServerBackPressure, TinyRingsAndEarlyPausesStillGiveEveryReply) {
  std::vector<std::string> streams;
  for (std::uint32_t i = 0; i < 8; ++i) {
    streams.push_back(workload(200 + i, "b" + std::to_string(i) + ":", 3000, false));
  }
  ServerConfig config = sharded(4);
  config.queue_capacity = 2;
  config.overflow_limit = 4;
  expect_same(run_streams(config, streams), run_streams(kReference, streams));
}

// Invariant 4: clients that send cross-shard commands and leave without reading their replies.
// The Responses that come back for them are dropped, the server keeps serving everyone else, and
// (under ASan) nothing leaks.
TEST(SnServer, ClientsThatLeaveMidStreamDontDisturbTheOthers) {
  const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
  Server server(table, sharded(4));
  server.start();
  for (std::uint32_t i = 0; i < 50; ++i) {
    const UniqueFd client = connect_to(server.port());
    const std::string stream = workload(300 + i, "gone:", 1000, false);
    static_cast<void>(::send(client.get(), stream.data(), stream.size(), MSG_NOSIGNAL));
    if (i % 2 == 0) {
      const linger reset{.l_onoff = 1, .l_linger = 0};  // close with a RST, not a FIN
      ::setsockopt(client.get(), SOL_SOCKET, SO_LINGER, &reset, sizeof reset);
    }
  }  // each client closes here, mostly before its replies are back
  const std::string stream = workload(400, "stays:", 2000, false);
  const std::string replies = run_stream(server.port(), stream);
  server.stop();
  expect_same({replies}, run_streams(kReference, {stream}));
}

// M7's candidate optimisations (docs/OPTIMISATIONS.md) change how shards wake each other, drain
// their rings and read their sockets, never what they reply. Each one, and all three at once,
// must still give locked mode's replies byte for byte, with tiny rings and early pauses as well.
struct Candidate {
  const char* name;
  coreshard::server::ShardTuning tuning;
  bool stop_at_short_read;
};

ServerConfig with(const Candidate& candidate, ServerConfig config) {
  config.tuning = candidate.tuning;
  config.limits.stop_at_short_read = candidate.stop_at_short_read;
  return config;
}

class SnCandidateTest : public ::testing::TestWithParam<Candidate> {};

INSTANTIATE_TEST_SUITE_P(
    Optimisations, SnCandidateTest,
    ::testing::Values(Candidate{"SuppressWakeups", {.suppress_wakeups = true}, false},
                      Candidate{"Prefetch", {.prefetch = true}, false},
                      Candidate{"StopAtShortRead", {}, true},
                      Candidate{"AllThree", {.suppress_wakeups = true, .prefetch = true}, true}),
    [](const auto& info) { return std::string(info.param.name); });

TEST_P(SnCandidateTest, OneStreamGetsLockedModesRepliesByteForByte) {
  const std::vector<std::string> streams{workload(7, "", 3000, /*whole_keyspace=*/true)};
  expect_same(run_streams(with(GetParam(), sharded(4)), streams), run_streams(kReference, streams));
}

TEST_P(SnCandidateTest, ConcurrentStreamsEachGetLockedModesReplies) {
  std::vector<std::string> streams;
  for (std::uint32_t i = 0; i < 8; ++i) {
    streams.push_back(workload(500 + i, "o" + std::to_string(i) + ":", 2000, false));
  }
  expect_same(run_streams(with(GetParam(), sharded(4)), streams), run_streams(kReference, streams));
}

// Rings of 2 are shorter than --prefetch's batches of 8, and a drain's budget is one ring's worth.
TEST_P(SnCandidateTest, TinyRingsAndEarlyPausesStillGiveEveryReply) {
  std::vector<std::string> streams;
  for (std::uint32_t i = 0; i < 8; ++i) {
    streams.push_back(workload(600 + i, "p" + std::to_string(i) + ":", 3000, false));
  }
  ServerConfig config = with(GetParam(), sharded(4));
  config.queue_capacity = 2;
  config.overflow_limit = 4;
  expect_same(run_streams(config, streams), run_streams(kReference, streams));
}

// --stop-at-short-read applies to locked mode as well.
TEST(LockedServer, StopAtShortReadKeepsEveryReply) {
  std::vector<std::string> streams;
  for (std::uint32_t i = 0; i < 8; ++i) {
    streams.push_back(workload(700 + i, "l" + std::to_string(i) + ":", 2000, false));
  }
  ServerConfig config{.mode = Mode::kLocked, .port = 0, .threads = 4};
  config.limits.stop_at_short_read = true;
  expect_same(run_streams(config, streams), run_streams(kReference, streams));
}

TEST(SnServer, RefusesMoreShardsThanItHasRingsFor) {
  const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
  EXPECT_THROW(Server(table, sharded(coreshard::server::kMaxShards + 1)), std::invalid_argument);
  ServerConfig odd = sharded(2);
  odd.queue_capacity = 6;
  EXPECT_THROW(Server(table, odd), std::invalid_argument) << "not a power of two";
}

}  // namespace
