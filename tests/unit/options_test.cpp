#include "server/options.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <sstream>
#include <string>
#include <utility>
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
  return {std::move(result), out.str(), err.str()};
}

TEST(ParseOptions, DefaultsToPort7379AndPrintsNothing) {
  const Outcome o = ParseArgs({});
  ASSERT_TRUE(std::holds_alternative<Options>(o.result)) << o.err;
  EXPECT_EQ(std::get<Options>(o.result).port, 7379);
  EXPECT_EQ(o.out, "");
  EXPECT_EQ(o.err, "");
}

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

TEST(VersionString, NamesTheBinaryAndItsBuild) {
  const std::string v = version_string();
  EXPECT_TRUE(v.starts_with("coreshard-server ")) << v;
  EXPECT_TRUE(v.ends_with(")")) << v;
}

}  // namespace
}  // namespace coreshard::server