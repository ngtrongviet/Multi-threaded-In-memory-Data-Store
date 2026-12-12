#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <ostream>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "resp/parser.h"
#include "resp/writer.h"
#include "util/buffer.h"

namespace coreshard::resp {

// Lets GoogleTest print a ParseStatus by name when an expectation fails.
void PrintTo(ParseStatus status, std::ostream* os) {
  switch (status) {
    case ParseStatus::Complete:
      *os << "Complete";
      return;
    case ParseStatus::NeedMore:
      *os << "NeedMore";
      return;
    case ParseStatus::Error:
      *os << "Error";
      return;
  }
  *os << "ParseStatus(" << static_cast<int>(status) << ")";
}

}  // namespace coreshard::resp

namespace {

using coreshard::Buffer;
namespace resp = coreshard::resp;
using resp::ParseStatus;
using Args = std::vector<std::string>;

// The bytes a client library sends for `args`: an array of bulk strings.
std::string Encode(const Args& args) {
  Buffer out;
  resp::write_array_header(out, args.size());
  for (const std::string& arg : args) {
    resp::write_bulk(out, arg);
  }
  const auto bytes = out.readable();
  return {bytes.data(), bytes.size()};
}

// The result of one parse() call, with the arguments copied so they outlive the input.
struct Parsed {
  ParseStatus status = ParseStatus::NeedMore;
  Args args;
  std::size_t consumed = 0;
  std::string error;
};

// Parses `wire` as the first bytes a new connection receives.
Parsed Parse(std::string_view wire) {
  resp::Parser parser;
  resp::Command command;
  Parsed result;
  result.status = parser.parse(wire, command, result.consumed);
  result.args.assign(command.args.begin(), command.args.end());
  result.error = std::string(command.error);
  return result;
}

// Feeds bytes to one Parser the way a connection will: they arrive in chunks, complete commands
// are taken off the front of the buffer, and a partial command waits for the next chunk.
class Feeder {
 public:
  void Feed(std::string_view bytes) {
    in_.append(bytes);
    while (true) {
      std::size_t consumed = 0;
      const ParseStatus status = parser_.parse(in_.readable(), command_, consumed);
      if (status == ParseStatus::NeedMore) {
        return;
      }
      if (status == ParseStatus::Error) {
        ADD_FAILURE() << "unexpected parse error: " << command_.error;
        return;
      }
      commands_.emplace_back(command_.args.begin(), command_.args.end());
      in_.consume(consumed);
    }
  }

  [[nodiscard]] const std::vector<Args>& commands() const { return commands_; }
  [[nodiscard]] bool idle() const { return in_.empty(); }

 private:
  Buffer in_;
  resp::Parser parser_;
  resp::Command command_;
  std::vector<Args> commands_;
};

// A frame as it appears on the wire, and the arguments it must parse into.
struct Frame {
  std::string wire;
  Args args;
};

Frame ArrayFrame(Args args) {
  std::string wire = Encode(args);
  return {std::move(wire), std::move(args)};
}

// What clients send, mixed with what a person types into telnet.
std::vector<Frame> SamplePipeline() {
  std::vector<Frame> frames;
  frames.reserve(9);
  frames.push_back(ArrayFrame({"PING"}));
  frames.push_back(ArrayFrame({"SET", "key", "value"}));
  frames.push_back(ArrayFrame({"SET", "empty", ""}));
  frames.push_back(ArrayFrame({"SET", "binary", std::string("\r\n\0$*\r\n", 7)}));
  frames.push_back({"GET key\r\n", {"GET", "key"}});
  frames.push_back(ArrayFrame({"MSET", "a", "1", "b", "2", "c", "3"}));
  frames.push_back(ArrayFrame({"ECHO", std::string(300, 'x')}));
  frames.push_back({"  PING\n", {"PING"}});
  frames.push_back(ArrayFrame({"INCRBY", "n", "-9223372036854775808"}));
  return frames;
}

// The sample pipeline three times over, as one stream of bytes, with the commands it must yield.
std::pair<std::string, std::vector<Args>> LongPipeline() {
  std::string wire;
  std::vector<Args> commands;
  for (int round = 0; round < 3; ++round) {
    for (Frame& frame : SamplePipeline()) {
      wire += frame.wire;
      commands.push_back(std::move(frame.args));
    }
  }
  return {std::move(wire), std::move(commands)};
}

// --- What clients send: arrays of bulk strings ---

TEST(RespParser, ParsesAnArrayOfBulkStrings) {
  const std::string wire = Encode({"SET", "key", "value"});
  const Parsed parsed = Parse(wire);
  EXPECT_EQ(parsed.status, ParseStatus::Complete);
  EXPECT_EQ(parsed.args, (Args{"SET", "key", "value"}));
  EXPECT_EQ(parsed.consumed, wire.size());
}

TEST(RespParser, EmptyBulkStringIsAnEmptyArgument) {
  EXPECT_EQ(Parse("*2\r\n$3\r\nGET\r\n$0\r\n\r\n").args, (Args{"GET", ""}));
}

TEST(RespParser, BinaryValuesKeepCrLfAndNul) {
  const std::string value("a\r\n\0b", 5);
  EXPECT_EQ(Parse(Encode({"SET", "k", value})).args, (Args{"SET", "k", value}));
}

TEST(RespParser, ArgumentsAreViewsIntoTheInputNotCopies) {
  const std::string wire = "*1\r\n$4\r\nPING\r\n";
  resp::Parser parser;
  resp::Command command;
  std::size_t consumed = 0;
  ASSERT_EQ(parser.parse(wire, command, consumed), ParseStatus::Complete);
  ASSERT_EQ(command.args.size(), 1U);
  EXPECT_EQ(command.args[0].data(), wire.data() + 8);  // just after "*1\r\n$4\r\n"
}

TEST(RespParser, ParsesOnlyTheFirstOfSeveralPipelinedFrames) {
  const std::string first = Encode({"PING"});
  const Parsed parsed = Parse(first + Encode({"ECHO", "hi"}));
  EXPECT_EQ(parsed.args, Args{"PING"});
  EXPECT_EQ(parsed.consumed, first.size());
}

TEST(RespParser, ZeroAndNullArraysAreCommandsWithNoArguments) {
  // Redis skips both without replying; the connection will too.
  for (const std::string_view wire : {std::string_view("*0\r\n"), std::string_view("*-1\r\n")}) {
    const Parsed parsed = Parse(wire);
    EXPECT_EQ(parsed.status, ParseStatus::Complete) << wire;
    EXPECT_TRUE(parsed.args.empty()) << wire;
    EXPECT_EQ(parsed.consumed, wire.size()) << wire;
  }
}

// --- What people type: inline commands ---

TEST(RespParser, InlineCommandsSplitOnSpacesAndTabs) {
  const Parsed parsed = Parse("  SET  key\tvalue \r\n");
  EXPECT_EQ(parsed.status, ParseStatus::Complete);
  EXPECT_EQ(parsed.args, (Args{"SET", "key", "value"}));
  EXPECT_EQ(parsed.consumed, 19U);
}

TEST(RespParser, InlineAcceptsABareLineFeed) {
  // netcat sends a bare "\n"; Redis accepts it for inline commands, and so does coreshard.
  const Parsed parsed = Parse("PING\n");
  EXPECT_EQ(parsed.args, Args{"PING"});
  EXPECT_EQ(parsed.consumed, 5U);
}

TEST(RespParser, BlankInlineLineIsACommandWithNoArguments) {
  const Parsed parsed = Parse(" \r\n");
  EXPECT_EQ(parsed.status, ParseStatus::Complete);
  EXPECT_TRUE(parsed.args.empty());
  EXPECT_EQ(parsed.consumed, 3U);
}

TEST(RespParser, OtherRespTypesAtTheTopLevelAreInlineCommands) {
  // Only '*' starts an array. Redis reads anything else as an inline command, and so does
  // coreshard; the command table will then reject "+PING" as an unknown command.
  EXPECT_EQ(Parse("+PING\r\n").args, Args{"+PING"});
  EXPECT_EQ(Parse(":1\r\n").args, Args{":1"});
  EXPECT_EQ(Parse("$4\r\n").args, Args{"$4"});
  EXPECT_EQ(Parse("-ERR boom\r\n").args, (Args{"-ERR", "boom"}));
}

// --- Bytes arriving a few at a time ---

TEST(RespParser, EveryProperPrefixNeedsMoreAndConsumesNothing) {
  for (const Frame& frame : SamplePipeline()) {
    for (std::size_t n = 0; n < frame.wire.size(); ++n) {
      const Parsed parsed = Parse(std::string_view(frame.wire).substr(0, n));
      ASSERT_EQ(parsed.status, ParseStatus::NeedMore) << n << " bytes of " << frame.wire;
      ASSERT_EQ(parsed.consumed, 0U);
      ASSERT_TRUE(parsed.args.empty());
    }
  }
}

TEST(RespParser, PipelineSplitAtEveryByteBoundaryParsesIdentically) {
  const auto [wire, expected] = LongPipeline();
  for (std::size_t split = 0; split <= wire.size(); ++split) {
    Feeder feeder;
    feeder.Feed(std::string_view(wire).substr(0, split));
    feeder.Feed(std::string_view(wire).substr(split));
    ASSERT_EQ(feeder.commands(), expected) << "split at byte " << split;
    ASSERT_TRUE(feeder.idle()) << "split at byte " << split;
  }
}

TEST(RespParser, PipelineFedOneByteAtATimeParsesIdentically) {
  // Every call resumes the frame at a different place: inside a count, a length, a payload, or
  // between a CR and its LF.
  const auto [wire, expected] = LongPipeline();
  Feeder feeder;
  for (std::size_t i = 0; i < wire.size(); ++i) {
    feeder.Feed(std::string_view(wire).substr(i, 1));
  }
  EXPECT_EQ(feeder.commands(), expected);
  EXPECT_TRUE(feeder.idle());
}

TEST(RespParser, RandomChunkingsOfA10kCommandPipelineParseIdentically) {
  // 10,000 commands of random bytes (CR, LF, NUL, '*' and '$' included), cut into random chunks:
  // small ones that split almost every header, and large ones that hold many whole commands.
  std::mt19937 rng(20261212);
  std::uniform_int_distribution<int> byte(0, 255);
  std::uniform_int_distribution<std::size_t> arg_count(1, 5);
  std::uniform_int_distribution<std::size_t> arg_length(0, 40);
  std::string wire;
  std::vector<Args> expected;
  expected.reserve(10'000);
  for (int i = 0; i < 10'000; ++i) {
    Args args(arg_count(rng));
    for (std::string& arg : args) {
      arg.resize(arg_length(rng));
      for (char& c : arg) {
        c = static_cast<char>(byte(rng));
      }
    }
    wire += Encode(args);
    expected.push_back(std::move(args));
  }
  for (unsigned seed = 1; seed <= 4; ++seed) {
    std::mt19937 chunk_rng(seed);
    std::uniform_int_distribution<std::size_t> chunk(1, seed % 2 == 0 ? 64 : 4096);
    Feeder feeder;
    for (std::size_t pos = 0; pos < wire.size();) {
      const std::size_t n = std::min(chunk(chunk_rng), wire.size() - pos);
      feeder.Feed(std::string_view(wire).substr(pos, n));
      pos += n;
    }
    ASSERT_EQ(feeder.commands(), expected) << "chunk seed " << seed;
    ASSERT_TRUE(feeder.idle());
  }
}

TEST(RespParser, MaximumArrayTricklingInTakesLinearTime) {
  // A client may send a big command a few bytes at a time. Each call must carry on where the
  // last one stopped. If parse() went back to the frame's first byte on every call, this test
  // would check about 6 billion bulk headers and run for minutes instead of milliseconds.
  constexpr std::size_t kChunk = 512;
  std::string wire = "*" + std::to_string(resp::kMaxArgs) + "\r\n";
  wire.reserve(wire.size() + resp::kMaxArgs * 6);
  for (std::size_t i = 0; i < resp::kMaxArgs; ++i) {
    wire += "$0\r\n\r\n";
  }
  Buffer in;
  resp::Parser parser;
  resp::Command command;
  for (std::size_t pos = 0; pos < wire.size(); pos += kChunk) {
    in.append(std::string_view(wire).substr(pos, kChunk));
    std::size_t consumed = 0;
    const ParseStatus status = parser.parse(in.readable(), command, consumed);
    if (pos + kChunk < wire.size()) {
      ASSERT_EQ(status, ParseStatus::NeedMore) << "after " << pos + kChunk << " bytes";
      continue;
    }
    ASSERT_EQ(status, ParseStatus::Complete);
    EXPECT_EQ(command.args.size(), resp::kMaxArgs);
    EXPECT_EQ(consumed, wire.size());
  }
}

// --- The spec's limits ---

TEST(RespParser, AcceptsExactlyTheMaximumNumberOfArguments) {
  std::string wire = "*" + std::to_string(resp::kMaxArgs) + "\r\n";
  wire.reserve(wire.size() + resp::kMaxArgs * 6);
  for (std::size_t i = 0; i < resp::kMaxArgs; ++i) {
    wire += "$0\r\n\r\n";
  }
  const Parsed parsed = Parse(wire);
  EXPECT_EQ(parsed.status, ParseStatus::Complete);
  EXPECT_EQ(parsed.args.size(), resp::kMaxArgs);
  EXPECT_EQ(parsed.consumed, wire.size());
}

TEST(RespParser, RejectsALargerArrayAtItsHeader) {
  // Rejected from the header alone, before a single argument has arrived.
  EXPECT_EQ(Parse("*" + std::to_string(resp::kMaxArgs + 1) + "\r\n").status, ParseStatus::Error);
  EXPECT_EQ(Parse("*99999999999999999999999\r\n").status, ParseStatus::Error);  // beyond 64 bits
}

TEST(RespParser, AcceptsABulkStringOfExactlyTheMaximumSize) {
  std::string wire = "*1\r\n$" + std::to_string(resp::kMaxBulkBytes) + "\r\n";
  const std::size_t payload_offset = wire.size();
  wire.append(resp::kMaxBulkBytes, 'v');
  wire += "\r\n";
  resp::Parser parser;
  resp::Command command;
  std::size_t consumed = 0;
  ASSERT_EQ(parser.parse(wire, command, consumed), ParseStatus::Complete);
  ASSERT_EQ(command.args.size(), 1U);
  EXPECT_EQ(command.args[0].size(), resp::kMaxBulkBytes);
  EXPECT_EQ(command.args[0].data(), wire.data() + payload_offset);  // 64 MiB, and not copied
  EXPECT_EQ(consumed, wire.size());
}

TEST(RespParser, RejectsALargerBulkStringAtItsHeader) {
  EXPECT_EQ(Parse("*1\r\n$" + std::to_string(resp::kMaxBulkBytes + 1) + "\r\n").status,
            ParseStatus::Error);
}

TEST(RespParser, InlineLinesMayHoldAtMost64KiB) {
  const std::string longest(resp::kMaxInlineBytes, 'a');
  const Parsed ok = Parse(longest + "\n");
  EXPECT_EQ(ok.status, ParseStatus::Complete);
  EXPECT_EQ(ok.args, Args{longest});
  EXPECT_EQ(Parse(longest).status, ParseStatus::NeedMore);  // a '\n' may still arrive
  EXPECT_EQ(Parse(longest + "a").status, ParseStatus::Error);
  EXPECT_EQ(Parse(longest + "a\n").status, ParseStatus::Error);
}

// --- Memory ---

TEST(RespParser, DoesNotReserveWhatAClientOnlyAnnounces) {
  // "*1048576\r\n" alone claims a million arguments. Believing it would cost 16 MiB of
  // string_views per connection before a single argument had arrived.
  resp::Parser parser;
  resp::Command command;
  std::size_t consumed = 0;
  EXPECT_EQ(parser.parse(std::string_view("*1048576\r\n"), command, consumed),
            ParseStatus::NeedMore);
  EXPECT_LE(command.args.capacity(), 1024U);
}

TEST(RespParser, ReusedCommandKeepsItsCapacity) {
  resp::Parser parser;
  resp::Command command;
  std::size_t consumed = 0;
  const std::string big = Encode(Args(100, "x"));
  ASSERT_EQ(parser.parse(big, command, consumed), ParseStatus::Complete);
  const std::size_t capacity = command.args.capacity();
  const std::string small = Encode({"GET", "k"});
  ASSERT_EQ(parser.parse(small, command, consumed), ParseStatus::Complete);
  EXPECT_EQ(command.args.size(), 2U);
  EXPECT_EQ(command.args.capacity(), capacity);  // cleared, not freed: no allocation once warm
}

// --- Malformed frames ---

constexpr std::string_view kBadCount = "ERR Protocol error: invalid multibulk length";
constexpr std::string_view kBadLength = "ERR Protocol error: invalid bulk length";
constexpr std::string_view kNotBulk = "ERR Protocol error: expected '$'";
constexpr std::string_view kNoCrlf = "ERR Protocol error: expected CRLF after a bulk string";

struct MalformedCase {
  std::string_view name;
  std::string_view wire;
  std::string_view error;  // the reply text parse() must give
};

// Lets a failure message name the case instead of dumping its bytes.
void PrintTo(const MalformedCase& c, std::ostream* os) { *os << c.name; }

class RespParserMalformed : public ::testing::TestWithParam<MalformedCase> {};

TEST_P(RespParserMalformed, IsAnErrorWithTheRightReply) {
  const Parsed parsed = Parse(GetParam().wire);
  EXPECT_EQ(parsed.status, ParseStatus::Error);
  EXPECT_EQ(parsed.error, GetParam().error);
  EXPECT_EQ(parsed.consumed, 0U);
  EXPECT_TRUE(parsed.args.empty());
}

TEST_P(RespParserMalformed, IsAnErrorWhenFedOneByteAtATime) {
  // A parser that resumes a frame must still catch the bad byte, as soon as it arrives.
  const std::string_view wire = GetParam().wire;
  Buffer in;
  resp::Parser parser;
  resp::Command command;
  for (std::size_t i = 0; i < wire.size(); ++i) {
    in.append(wire.substr(i, 1));
    std::size_t consumed = 0;
    const ParseStatus status = parser.parse(in.readable(), command, consumed);
    if (status == ParseStatus::Error) {
      EXPECT_EQ(command.error, GetParam().error);
      return;
    }
    ASSERT_EQ(status, ParseStatus::NeedMore) << "after " << i + 1 << " bytes";
  }
  ADD_FAILURE() << "no error after all " << wire.size() << " bytes";
}

INSTANTIATE_TEST_SUITE_P(
    Frames, RespParserMalformed,
    ::testing::Values(MalformedCase{"NegativeCount", "*-5\r\n", kBadCount},
                      MalformedCase{"NegativeZeroCount", "*-0\r\n", kBadCount},
                      MalformedCase{"NonNumericCount", "*abc\r\n", kBadCount},
                      MalformedCase{"LeadingZeroCount", "*01\r\n$4\r\nPING\r\n", kBadCount},
                      MalformedCase{"PlusSignCount", "*+1\r\n$4\r\nPING\r\n", kBadCount},
                      MalformedCase{"EmptyCount", "*\r\n", kBadCount},
                      MalformedCase{"LfWithoutCrAfterCount", "*1\n$4\r\nPING\r\n", kBadCount},
                      MalformedCase{"BadByteRightAfterCount", "*1x", kBadCount},
                      MalformedCase{"NonNumericBulkLength", "*1\r\n$abc\r\n", kBadLength},
                      MalformedCase{"NullBulkInsideACommand", "*1\r\n$-1\r\n", kBadLength},
                      MalformedCase{"LeadingZeroBulkLength", "*1\r\n$04\r\nPING\r\n", kBadLength},
                      MalformedCase{"LfWithoutCrAfterBulkLength", "*1\r\n$4\nPING\r\n", kBadLength},
                      MalformedCase{"NoCrlfAfterPayload", "*1\r\n$4\r\nPINGxy", kNoCrlf},
                      MalformedCase{"LfWithoutCrAfterPayload", "*1\r\n$4\r\nPING\n", kNoCrlf},
                      MalformedCase{"CrWithoutLfAfterPayload", "*1\r\n$4\r\nPING\rx", kNoCrlf},
                      MalformedCase{"SimpleStringInsideACommand", "*1\r\n+OK\r\n", kNotBulk},
                      MalformedCase{"IntegerInsideACommand", "*1\r\n:1\r\n", kNotBulk},
                      MalformedCase{"ErrorInsideACommand", "*1\r\n-ERR\r\n", kNotBulk},
                      MalformedCase{"NestedArray", "*1\r\n*1\r\n$4\r\nPING\r\n", kNotBulk}),
    [](const ::testing::TestParamInfo<MalformedCase>& info) {
      return std::string(info.param.name);
    });

}  // namespace
