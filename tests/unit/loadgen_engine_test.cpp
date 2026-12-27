// The load generator's engine against an in-process server, in both modes: the preload sets every
// key, open and closed loops complete every measured request without an error, and the validity
// rules reject what the spec says a run must not contain. No test here asserts a latency or a send
// lag: on a shared CI runner, under a sanitizer, those measure the runner. The tests do check how
// the two clocks relate, which holds on any machine.
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>

#include "cmd/table.h"
#include "loadgen/engine.h"
#include "server/server.h"
#include "util/fd.h"

namespace {

using coreshard::UniqueFd;
using coreshard::loadgen::Config;
using coreshard::loadgen::Distribution;
using coreshard::loadgen::invalid_reasons;
using coreshard::loadgen::Limits;
using coreshard::loadgen::Mode;
using coreshard::loadgen::parse_mix;
using coreshard::loadgen::Result;
using coreshard::loadgen::run;
using coreshard::server::Server;

// DBSIZE over a fresh connection; the reply is ":<n>\r\n".
std::string dbsize(std::uint16_t port) {
  UniqueFd client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
    ADD_FAILURE() << "connect: " << std::generic_category().message(errno);
    return {};
  }
  constexpr std::string_view kRequest = "*1\r\n$6\r\nDBSIZE\r\n";
  if (::send(client.get(), kRequest.data(), kRequest.size(), MSG_NOSIGNAL) !=
      static_cast<ssize_t>(kRequest.size())) {
    ADD_FAILURE() << "send";
    return {};
  }
  std::string reply;
  char byte = 0;
  while (!reply.ends_with("\r\n") && ::recv(client.get(), &byte, 1, 0) == 1) {
    reply += byte;
  }
  return reply;
}

class LoadgenEngineTest : public ::testing::TestWithParam<coreshard::server::Mode> {
 protected:
  Config config_for(Mode mode) const {
    Config config;
    config.port = server_.port();
    config.threads = 2;
    config.connections = 2;
    config.mode = mode;
    config.workload.keys.count = 5000;
    return config;
  }

  coreshard::cmd::CommandTable table_ = coreshard::cmd::make_command_table();
  // PreloadSetsEveryKey's DBSIZE holds every stripe: 2 x 16 = 32, within TSan's limit
  // (ServerConfig).
  Server server_{table_, {.mode = GetParam(), .port = 0, .threads = 2, .stripes_per_thread = 16}};
};

INSTANTIATE_TEST_SUITE_P(Modes, LoadgenEngineTest,
                         ::testing::Values(coreshard::server::Mode::kLocked,
                                           coreshard::server::Mode::kSharedNothing),
                         [](const auto& info) {
                           return std::string(coreshard::server::mode_name(info.param));
                         });

TEST_P(LoadgenEngineTest, PreloadSetsEveryKey) {
  server_.start();
  const Result result = run(config_for(Mode::Preload));
  EXPECT_EQ(result.scheduled, 5000U);
  EXPECT_EQ(result.completed, 5000U);
  EXPECT_EQ(result.error_replies, 0U);
  EXPECT_TRUE(result.failures.empty());
  EXPECT_EQ(dbsize(server_.port()), ":5000\r\n");
}

// Every request due in the window is sent, answered and timed; none is lost at the window's end.
TEST_P(LoadgenEngineTest, OpenLoopCompletesEveryMeasuredRequest) {
  server_.start();
  Config config = config_for(Mode::Open);
  config.rate = 4000.0;
  config.warmup_s = 0.1;
  config.duration_s = 0.5;
  const Result result = run(config);
  // Poisson: 2,000 expected, a standard deviation of about 45.
  EXPECT_GT(result.scheduled, 1700U);
  EXPECT_LT(result.scheduled, 2300U);
  EXPECT_EQ(result.completed, result.scheduled);
  EXPECT_EQ(result.unfinished(), 0U);
  EXPECT_EQ(result.error_replies, 0U);
  EXPECT_EQ(result.connection_errors, 0U);
  EXPECT_EQ(static_cast<std::uint64_t>(result.latency.count()), result.completed);
  EXPECT_EQ(static_cast<std::uint64_t>(result.send_lag.count()), result.scheduled);
  EXPECT_EQ(result.thread_cpu.size(), 2U);
  // Each request goes out at or after its intended time, so timed from the send none is slower:
  // every percentile from the send is at most the same percentile from the intended time.
  EXPECT_EQ(result.latency_from_send.count(), result.latency.count());
  EXPECT_LE(result.latency_from_send.at_percentile(50.0), result.latency.at_percentile(50.0));
  EXPECT_LE(result.latency_from_send.at_percentile(99.0), result.latency.at_percentile(99.0));
  EXPECT_LE(result.latency_from_send.max(), result.latency.max());
}

TEST_P(LoadgenEngineTest, ClosedLoopKeepsEveryConnectionBusy) {
  server_.start();
  Config config = config_for(Mode::Closed);
  config.pipeline = 8;
  config.duration_s = 0.3;
  const Result result = run(config);
  EXPECT_GT(result.completed, 100U);
  EXPECT_EQ(result.unfinished(), 0U);
  EXPECT_EQ(result.error_replies, 0U);
  EXPECT_EQ(result.send_lag.count(), 0);  // nothing is scheduled, so nothing can be late
  // Closed loop: a request's intended time is its send, so the two clocks agree exactly.
  EXPECT_EQ(result.latency_from_send.count(), result.latency.count());
  EXPECT_EQ(result.latency_from_send.at_percentile(50.0), result.latency.at_percentile(50.0));
  EXPECT_EQ(result.latency_from_send.max(), result.latency.max());
}

TEST_P(LoadgenEngineTest, MgetAndZipfWorkloadsRun) {
  server_.start();
  Config config = config_for(Mode::Open);
  config.rate = 2000.0;
  config.duration_s = 0.3;
  config.workload.mix = parse_mix("mget:100");
  config.workload.mix.mget_keys = 10;
  config.workload.distribution = Distribution::Zipf;
  const Result result = run(config);
  EXPECT_GT(result.completed, 0U);
  EXPECT_EQ(result.unfinished(), 0U);
  EXPECT_EQ(result.error_replies, 0U);
}

TEST(LoadgenEngine, ARefusedConnectionStopsTheRunBeforeItStarts) {
  std::uint16_t port = 0;
  {
    // A port that was free a moment ago, with nothing listening on it now.
    const UniqueFd probe(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(probe.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address), 0);
    socklen_t length = sizeof address;
    ASSERT_EQ(::getsockname(probe.get(), reinterpret_cast<sockaddr*>(&address), &length), 0);
    port = ntohs(address.sin_port);
  }
  Config config;
  config.port = port;
  config.duration_s = 0.1;
  EXPECT_THROW((void)run(config), std::system_error);
}

TEST(LoadgenEngine, ARunWithErrorsLagOrABusyThreadIsInvalid) {
  Config config;
  config.mode = Mode::Open;
  const Limits limits;
  {
    Result fine;
    fine.scheduled = fine.completed = 10;
    fine.thread_cpu = {0.5};
    fine.send_lag.record(20'000);  // 20 us
    EXPECT_TRUE(invalid_reasons(fine, config, limits).empty());
  }
  Result errors;
  errors.scheduled = errors.completed = 10;
  errors.error_replies = 1;
  EXPECT_EQ(invalid_reasons(errors, config, limits).size(), 1U);

  Result fell_behind;
  fell_behind.scheduled = 10;
  fell_behind.completed = 9;
  EXPECT_EQ(invalid_reasons(fell_behind, config, limits).size(), 1U);

  Result late;
  late.scheduled = late.completed = 100;
  for (int i = 0; i < 100; ++i) {
    late.send_lag.record(i < 98 ? 1'000 : 5'000'000);  // p99 at 5 ms
  }
  EXPECT_EQ(invalid_reasons(late, config, limits).size(), 1U);

  Result busy;
  busy.scheduled = busy.completed = 10;
  busy.thread_cpu = {0.2, 0.95};
  EXPECT_EQ(invalid_reasons(busy, config, limits).size(), 1U);

  Result stopped;
  stopped.failures = {"the server closed a connection"};
  EXPECT_EQ(invalid_reasons(stopped, config, limits).size(), 2U);  // and nothing completed
}

}  // namespace
