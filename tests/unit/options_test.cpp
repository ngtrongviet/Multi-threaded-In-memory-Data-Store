#include "server/options.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace coreshard::server {
namespace {

// What one run of parse_options() produced, plus everything it printed.
struct Outcome {
  ParseResult result;
  std::string out;
  std::string err;
};

// Runs parse_options() on a fake command line; the program name is added for you.
Outcome ParseArgs(std::initializer_list<const char*> args) {
  std::vector<const char*> argv{"coreshard-server"};
  argv.insert(argv.end(), args);
  std::ostringstream out;
  std::ostringstream err;
  ParseResult result = parse_options(argv, out, err);
  return {result, out.str(), err.str()};
}

TEST(ParseOptions, DefaultsToPort7379AndPrintsNothing) {
  const Outcome o = ParseArgs({});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  EXPECT_EQ(std::get<Options>(o.result).port, 7379);
  EXPECT_EQ(o.out, "");
  EXPECT_EQ(o.err, "");
}

TEST(ParseOptions, DefaultsToOneUnpinnedLockedThread) {
  const Outcome o = ParseArgs({});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  const auto& options = std::get<Options>(o.result);
  EXPECT_EQ(options.mode, Mode::kLocked);
  EXPECT_EQ(options.threads, 1U);
  EXPECT_TRUE(options.cpus.empty());
}

// The spec's own command line for M3 (tasks 1 and 2).
TEST(ParseOptions, ReadsModeThreadsAndCpus) {
  const Outcome o = ParseArgs({"--mode=locked", "--threads", "4", "--cpus", "0,2,4,6"});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  const auto& options = std::get<Options>(o.result);
  EXPECT_EQ(options.mode, Mode::kLocked);
  EXPECT_EQ(options.threads, 4U);
  EXPECT_EQ(options.cpus, (std::vector<int>{0, 2, 4, 6}));
  EXPECT_EQ(mode_name(options.mode), "locked");
}

// Spec M4: shared-nothing mode, and the ring size the back-pressure test lowers to 8.
TEST(ParseOptions, ReadsShardedModeAndItsQueueCapacity) {
  const Outcome o = ParseArgs({"--mode", "sn", "--threads", "4", "--queue-capacity", "8"});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  const auto& options = std::get<Options>(o.result);
  EXPECT_EQ(options.mode, Mode::kSharedNothing);
  EXPECT_EQ(mode_name(options.mode), "sn");
  EXPECT_EQ(options.threads, 4U);
  EXPECT_EQ(options.queue_capacity, 8U);
  const Outcome defaults = ParseArgs({"--mode=sn"});
  ASSERT_TRUE(std::holds_alternative<Options>(defaults.result)) << defaults.err;
  EXPECT_EQ(std::get<Options>(defaults.result).queue_capacity, 4096U);
}

// M7's candidate optimisations: each off unless asked for, and the startup line names those on.
TEST(ParseOptions, ReadsTheOptimisationFlagsOffByDefault) {
  const Outcome defaults = ParseArgs({"--mode=sn"});
  ASSERT_TRUE(std::holds_alternative<Options>(defaults.result)) << defaults.err;
  const auto& off = std::get<Options>(defaults.result);
  EXPECT_FALSE(off.suppress_wakeups);
  EXPECT_FALSE(off.prefetch);
  EXPECT_FALSE(off.stop_at_short_read);
  EXPECT_EQ(optimisations(off), "");

  const Outcome o =
      ParseArgs({"--mode=sn", "--prefetch", "--stop-at-short-read", "--suppress-wakeups"});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  const auto& on = std::get<Options>(o.result);
  EXPECT_TRUE(on.suppress_wakeups);
  EXPECT_TRUE(on.prefetch);
  EXPECT_TRUE(on.stop_at_short_read);
  EXPECT_EQ(optimisations(on), "suppress-wakeups,prefetch,stop-at-short-read");

  const Outcome locked = ParseArgs({"--stop-at-short-read"});  // the one for both modes
  ASSERT_TRUE(std::holds_alternative<Options>(locked.result)) << locked.err;
  EXPECT_EQ(optimisations(std::get<Options>(locked.result)), "stop-at-short-read");
}

TEST(ParseOptions, AllowsManyThreadsInLockedModeOnly) {
  EXPECT_TRUE(std::holds_alternative<Options>(ParseArgs({"--threads", "65"}).result));
  EXPECT_TRUE(std::holds_alternative<Options>(ParseArgs({"--mode=sn", "--threads", "64"}).result));
}

TEST(ParseOptions, ChecksTheCpuCountAgainstThreadsGivenAfterIt) {
  const Outcome o = ParseArgs({"--cpus", "3,1", "--threads", "2"});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  EXPECT_EQ(std::get<Options>(o.result).cpus, (std::vector<int>{3, 1}));
}

// Each refused command line must fail with a non-zero exit code and an error naming `option`.
struct Refused {
  std::vector<const char*> args;
  std::string_view option;
};

class RejectsThreadingOption : public ::testing::TestWithParam<Refused> {};

TEST_P(RejectsThreadingOption, WithNonZeroExitCodeAndAnErrorNamingTheOption) {
  std::vector<const char*> argv{"coreshard-server"};
  argv.insert(argv.end(), GetParam().args.begin(), GetParam().args.end());
  std::ostringstream out;
  std::ostringstream err;
  const ParseResult result = parse_options(argv, out, err);
  ASSERT_TRUE(std::holds_alternative<ExitCode>(result)) << "accepted: " << GetParam().option;
  EXPECT_NE(std::get<ExitCode>(result).value, 0);
  EXPECT_NE(err.str().find(GetParam().option), std::string::npos) << err.str();
  EXPECT_EQ(out.str(), "");
}

INSTANTIATE_TEST_SUITE_P(
    BadValues, RejectsThreadingOption,
    ::testing::Values(
        Refused{{"--mode", "shared"}, "--mode"}, Refused{{"--mode", "LOCKED"}, "--mode"},
        Refused{{"--mode", ""}, "--mode"}, Refused{{"--threads", "0"}, "--threads"},
        Refused{{"--threads", "257"}, "--threads"}, Refused{{"--threads", "-1"}, "--threads"},
        Refused{{"--threads", "four"}, "--threads"}, Refused{{"--cpus", "-1"}, "--cpus"},
        Refused{{"--cpus", "1024"}, "--cpus"}, Refused{{"--cpus", "0,x"}, "--cpus"},
        Refused{{"--threads", "4", "--cpus", "0,2"}, "--cpus"},
        Refused{{"--cpus", "0,1"}, "--cpus"},  // two CPUs, one thread
        Refused{{"--mode=sn", "--threads", "65"}, "--threads"},
        Refused{{"--mode=sn", "--queue-capacity", "6"}, "--queue-capacity"},
        Refused{{"--mode=sn", "--queue-capacity", "1"}, "--queue-capacity"},
        Refused{{"--mode=sn", "--queue-capacity", "131072"}, "--queue-capacity"},
        Refused{{"--mode=sn", "--queue-capacity", "8x"}, "--queue-capacity"},
        Refused{{"--queue-capacity", "8"}, "--queue-capacity"},  // locked mode
        Refused{{"--suppress-wakeups"}, "--suppress-wakeups"},   // locked mode
        Refused{{"--mode=locked", "--prefetch"}, "--prefetch"},
        Refused{{"--mode=sn", "--prefetch=maybe"}, "--prefetch"}));

TEST(ParseOptions, ReadsPortAsSeparateArgument) {
  const Outcome o = ParseArgs({"--port", "6380"});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  EXPECT_EQ(std::get<Options>(o.result).port, 6380);
}

TEST(ParseOptions, ReadsPortWithEqualsSign) {
  const Outcome o = ParseArgs({"--port=6381"});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  EXPECT_EQ(std::get<Options>(o.result).port, 6381);
}

TEST(ParseOptions, AcceptsBothEndsOfThePortRange) {
  for (const char* port : {"1", "65535"}) {
    const Outcome o = ParseArgs({"--port", port});
    ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << port << ": " << o.err;
    EXPECT_EQ(std::to_string(std::get<Options>(o.result).port), port);
  }
}

// Every malformed or out-of-range port must be refused with a non-zero exit code and an error
// that names the option, so a typo in a benchmark script fails loudly instead of using 7379.
class RejectsPort : public ::testing::TestWithParam<const char*> {};

TEST_P(RejectsPort, WithNonZeroExitCodeAndAnErrorNamingTheOption) {
  const Outcome o = ParseArgs({"--port", GetParam()});
  ASSERT_TRUE(std::holds_alternative<ExitCode>(o.result))
      << "--port '" << GetParam() << "' was accepted";
  EXPECT_NE(std::get<ExitCode>(o.result).value, 0);
  EXPECT_NE(o.err.find("--port"), std::string::npos) << o.err;
  EXPECT_EQ(o.out, "");
}

INSTANTIATE_TEST_SUITE_P(OutOfRangeOrMalformed, RejectsPort,
                         ::testing::Values("0", "65536", "-1", "abc", "6380x", "7379.5", ""));

TEST(ParseOptions, RejectsPortWithoutAValue) {
  const Outcome o = ParseArgs({"--port"});
  ASSERT_TRUE(std::holds_alternative<ExitCode>(o.result));
  EXPECT_NE(std::get<ExitCode>(o.result).value, 0);
  EXPECT_NE(o.err.find("--port"), std::string::npos) << o.err;
}

TEST(ParseOptions, RejectsUnknownOption) {
  const Outcome o = ParseArgs({"--prot", "6380"});  // a typo must not be silently ignored
  ASSERT_TRUE(std::holds_alternative<ExitCode>(o.result));
  EXPECT_NE(std::get<ExitCode>(o.result).value, 0);
  EXPECT_NE(o.err.find("--prot"), std::string::npos) << o.err;
}

TEST(ParseOptions, VersionPrintsTheVersionLineAndExitsZero) {
  const Outcome o = ParseArgs({"--version"});
  ASSERT_TRUE(std::holds_alternative<ExitCode>(o.result));
  EXPECT_EQ(std::get<ExitCode>(o.result).value, 0);
  EXPECT_EQ(o.out, version_string() + "\n");
  EXPECT_EQ(o.err, "");
}

TEST(ParseOptions, HelpExitsZeroAndDocumentsPortWithItsDefault) {
  const Outcome o = ParseArgs({"--help"});
  ASSERT_TRUE(std::holds_alternative<ExitCode>(o.result));
  EXPECT_EQ(std::get<ExitCode>(o.result).value, 0);
  EXPECT_NE(o.out.find("--port"), std::string::npos) << o.out;
  EXPECT_NE(o.out.find("7379"), std::string::npos) << o.out;
}

TEST(ParseOptions, HelpDocumentsTheThreadingOptions) {
  const Outcome o = ParseArgs({"--help"});
  for (const char* option : {"--mode", "--threads", "--cpus", "locked", "sn", "--queue-capacity",
                             "--suppress-wakeups", "--prefetch", "--stop-at-short-read"}) {
    EXPECT_NE(o.out.find(option), std::string::npos) << option << " in:\n" << o.out;
  }
}

TEST(VersionString, NamesTheBinaryAndItsBuild) {
  const std::string v = version_string();
  EXPECT_TRUE(v.starts_with("coreshard-server ")) << v;
  EXPECT_TRUE(v.ends_with(")")) << v;
}

}  // namespace
}  // namespace coreshard::server
