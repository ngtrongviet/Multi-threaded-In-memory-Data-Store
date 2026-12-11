#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "resp/writer.h"
#include "util/buffer.h"

namespace {

using coreshard::Buffer;
namespace resp = coreshard::resp;

std::string_view Text(const Buffer& buffer) {
  const auto bytes = buffer.readable();
  return {bytes.data(), bytes.size()};
}

TEST(RespWriter, SimpleStrings) {
  Buffer out;
  resp::write_ok(out);
  resp::write_simple(out, "PONG");
  EXPECT_EQ(Text(out), "+OK\r\n+PONG\r\n");
}

TEST(RespWriter, ErrorKeepsItsCodeAndText) {
  Buffer out;
  resp::write_error(out, "ERR unknown command 'foo'");
  EXPECT_EQ(Text(out), "-ERR unknown command 'foo'\r\n");
}

TEST(RespWriter, ErrorTurnsCrAndLfIntoSpacesSoTheReplyStaysOneLine) {
  // A client can send a command named "x\r\n+OK". Echoed raw, the client would read two replies,
  // an error and a forged +OK, and every reply after that would be off by one.
  Buffer out;
  resp::write_error(out, "ERR unknown command 'x\r\n+OK'");
  EXPECT_EQ(Text(out), "-ERR unknown command 'x  +OK'\r\n");
}

struct IntegerCase {
  std::int64_t value = 0;
  std::string_view wire;
};

class RespWriterInteger : public ::testing::TestWithParam<IntegerCase> {};

TEST_P(RespWriterInteger, WritesTheValueInDecimal) {
  Buffer out;
  resp::write_integer(out, GetParam().value);
  EXPECT_EQ(Text(out), GetParam().wire);
}

INSTANTIATE_TEST_SUITE_P(Range, RespWriterInteger,
                         ::testing::Values(IntegerCase{0, ":0\r\n"}, IntegerCase{1, ":1\r\n"},
                                           IntegerCase{-1, ":-1\r\n"},
                                           IntegerCase{1000, ":1000\r\n"},
                                           IntegerCase{std::numeric_limits<std::int64_t>::max(),
                                                       ":9223372036854775807\r\n"},
                                           IntegerCase{std::numeric_limits<std::int64_t>::min(),
                                                       ":-9223372036854775808\r\n"}));

TEST(RespWriter, BulkStringCarriesItsLength) {
  Buffer out;
  resp::write_bulk(out, "hello");
  EXPECT_EQ(Text(out), "$5\r\nhello\r\n");
}

TEST(RespWriter, EmptyBulkIsNotTheNullBulk) {
  Buffer out;
  resp::write_bulk(out, "");
  resp::write_null_bulk(out);
  EXPECT_EQ(Text(out), "$0\r\n\r\n$-1\r\n");
}

TEST(RespWriter, BulkIsBinarySafe) {
  // CR, LF and NUL inside a value are ordinary bytes: the length says where the value ends.
  constexpr std::string_view kValue("a\r\n\0b", 5);
  Buffer out;
  resp::write_bulk(out, kValue);
  EXPECT_EQ(Text(out), "$5\r\n" + std::string(kValue) + "\r\n");
}

TEST(RespWriter, ArraysAndTheNullArray) {
  Buffer out;
  resp::write_array_header(out, 2);
  resp::write_bulk(out, "a");
  resp::write_null_bulk(out);
  resp::write_array_header(out, 0);
  resp::write_null_array(out);
  EXPECT_EQ(Text(out), "*2\r\n$1\r\na\r\n$-1\r\n*0\r\n*-1\r\n");
}

TEST(RespWriter, PipelinedRepliesStayInOrder) {
  Buffer out;
  resp::write_ok(out);
  resp::write_integer(out, 42);
  resp::write_bulk(out, "v");
  resp::write_error(out, "ERR no");
  EXPECT_EQ(Text(out), "+OK\r\n:42\r\n$1\r\nv\r\n-ERR no\r\n");
}

TEST(RespWriter, LargeBulkKeepsEveryByte) {
  const std::string value(std::size_t{10} << 20, 'z');  // 10 MiB, as M1's integration test sends
  Buffer out;
  resp::write_bulk(out, value);
  const std::string_view wire = Text(out);
  EXPECT_EQ(wire.substr(0, 11), "$10485760\r\n");
  EXPECT_EQ(wire.substr(11, value.size()), value);
  EXPECT_EQ(wire.substr(11 + value.size()), "\r\n");
}

TEST(RespWriter, SteadyStateRepliesReuseOneBlockOfMemory) {
  // How a connection uses its output buffer: replies are appended, sent and consumed, over and
  // over. Nothing in the writer itself can allocate; this test pins the other half, that the
  // buffer stops allocating once it is big enough.
  Buffer out;
  auto one_round = [&out] {
    resp::write_ok(out);
    resp::write_integer(out, -12345);
    resp::write_bulk(out, "some value");
    resp::write_array_header(out, 2);
    resp::write_null_bulk(out);
    resp::write_error(out, "ERR wrong number of arguments for 'get' command");
    out.consume(out.size());
  };
  one_round();
  const std::size_t capacity = out.capacity();
  const char* const block = out.readable().data();  // empty, but still points into the block
  for (int i = 0; i < 10'000; ++i) {
    one_round();
  }
  EXPECT_EQ(out.capacity(), capacity);
  EXPECT_EQ(out.readable().data(), block);
}

}  // namespace
