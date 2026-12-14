// String commands, driven through the command table with a FakeClock. Replies are compared as
// the exact bytes a client receives.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "command_harness.h"
#include "resp/parser.h"
#include "store/store.h"

namespace {

using coreshard::test::CommandHarness;

constexpr std::string_view kOk = "+OK\r\n";
constexpr std::string_view kNil = "$-1\r\n";
constexpr std::string_view kSyntax = "-ERR syntax error\r\n";
constexpr std::string_view kNotInteger = "-ERR value is not an integer or out of range\r\n";
constexpr std::string_view kOverflow = "-ERR increment or decrement would overflow\r\n";
constexpr std::string_view kInvalidExpire = "-ERR invalid expire time in 'set' command\r\n";

// The bulk-string reply for `bytes`.
std::string Bulk(std::string_view bytes) {
  return "$" + std::to_string(bytes.size()) + "\r\n" + std::string(bytes) + "\r\n";
}

TEST(StringCommands, GetOfAMissingKeyIsNil) {
  CommandHarness h;
  EXPECT_EQ(h.run({"GET", "k"}), kNil);
}

TEST(StringCommands, SetThenGetIsBinarySafe) {
  CommandHarness h;
  const std::string key("k\0\r\n", 4);
  const std::string value("\0\r\n\xff", 4);
  EXPECT_EQ(h.run({"SET", key, value}), kOk);
  EXPECT_EQ(h.run({"GET", key}), Bulk(value));
  EXPECT_EQ(h.run({"SET", "empty", ""}), kOk);
  EXPECT_EQ(h.run({"GET", "empty"}), "$0\r\n\r\n");
}

// Spec M1 test: SET k v EX 10, then advance the clock 10 s: GET returns nil. With Redis's rule a
// key is still alive at exactly its expiry time, so nil comes one millisecond later.
TEST(StringCommands, SetExExpiresTheKeyAfterItsTtl) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", "10"}), kOk);
  h.clock().advance_ms(10'000);
  EXPECT_EQ(h.run({"GET", "k"}), Bulk("v"));
  h.clock().advance_ms(1);
  EXPECT_EQ(h.run({"GET", "k"}), kNil);
  EXPECT_EQ(h.store().size(), 0U);  // the GET deleted the expired key
}

TEST(StringCommands, SetPxCountsMilliseconds) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v", "PX", "1500"}), kOk);
  EXPECT_EQ(h.run({"PTTL", "k"}), ":1500\r\n");
  h.clock().advance_ms(1501);
  EXPECT_EQ(h.run({"GET", "k"}), kNil);
}

TEST(StringCommands, SetReplacesTheValueAndDropsTheTtl) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "old", "EX", "10"}), kOk);
  EXPECT_EQ(h.run({"SET", "k", "new"}), kOk);
  EXPECT_EQ(h.run({"GET", "k"}), Bulk("new"));
  EXPECT_EQ(h.run({"TTL", "k"}), ":-1\r\n");
}

TEST(StringCommands, SetNxOnlyCreates) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "1", "NX"}), kOk);
  EXPECT_EQ(h.run({"SET", "k", "2", "NX"}), kNil);
  EXPECT_EQ(h.run({"GET", "k"}), Bulk("1"));
}

TEST(StringCommands, SetXxOnlyReplaces) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "1", "XX"}), kNil);
  EXPECT_EQ(h.run({"GET", "k"}), kNil);
  EXPECT_EQ(h.run({"SET", "k", "1"}), kOk);
  EXPECT_EQ(h.run({"SET", "k", "2", "XX"}), kOk);
  EXPECT_EQ(h.run({"GET", "k"}), Bulk("2"));
}

TEST(StringCommands, SetNxAndXxTreatAnExpiredKeyAsMissing) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "1", "PX", "5"}), kOk);
  h.clock().advance_ms(6);
  EXPECT_EQ(h.run({"SET", "k", "2", "XX"}), kNil);
  EXPECT_EQ(h.run({"SET", "k", "3", "NX"}), kOk);
  EXPECT_EQ(h.run({"GET", "k"}), Bulk("3"));
}

TEST(StringCommands, SetOptionsIgnoreLetterCaseAndOrder) {
  CommandHarness h;
  EXPECT_EQ(h.run({"set", "k", "v", "nx", "ex", "10"}), kOk);
  EXPECT_EQ(h.run({"TTL", "k"}), ":10\r\n");
  EXPECT_EQ(h.run({"SET", "k", "w", "pX", "2000", "Xx"}), kOk);
  EXPECT_EQ(h.run({"PTTL", "k"}), ":2000\r\n");
  EXPECT_EQ(h.run({"SET", "k", "x", "NX", "NX"}), kNil);  // a repeated NX is harmless, as in Redis
}

// Spec M1 test and edge case: SET with both NX and XX.
TEST(StringCommands, SetRejectsNxWithXx) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v", "NX", "XX"}), kSyntax);
  EXPECT_EQ(h.run({"SET", "k", "v", "xx", "nx"}), kSyntax);
  EXPECT_EQ(h.run({"GET", "k"}), kNil);
}

TEST(StringCommands, SetRejectsMalformedOptions) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v", "EX"}), kSyntax);  // no value after EX
  EXPECT_EQ(h.run({"SET", "k", "v", "PX"}), kSyntax);
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", "10", "PX", "100"}), kSyntax);
  EXPECT_EQ(h.run({"SET", "k", "v", "PX", "100", "EX", "10"}), kSyntax);
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", "10", "extra"}), kSyntax);
  EXPECT_EQ(h.run({"SET", "k", "v", "FOO"}), kSyntax);
  EXPECT_EQ(h.run({"SET", "k", "v", "KEEPTTL"}), kSyntax);  // Redis options outside the scope
  EXPECT_EQ(h.run({"SET", "k", "v", "GET"}), kSyntax);
  EXPECT_EQ(h.run({"GET", "k"}), kNil);
}

// Spec edge cases: SET ... EX 0 and a negative EX.
TEST(StringCommands, SetRejectsExpiryTimesThatAreNotPositive) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", "0"}), kInvalidExpire);
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", "-5"}), kInvalidExpire);
  EXPECT_EQ(h.run({"SET", "k", "v", "PX", "0"}), kInvalidExpire);
  EXPECT_EQ(h.run({"SET", "k", "v", "PX", "-1"}), kInvalidExpire);
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", "ten"}), kNotInteger);
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", "+10"}), kNotInteger);
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", ""}), kNotInteger);
  EXPECT_EQ(h.run({"GET", "k"}), kNil);
}

TEST(StringCommands, SetRejectsDeadlinesBeyondInt64) {
  CommandHarness h;
  const std::int64_t room = std::numeric_limits<std::int64_t>::max() - h.clock().now_ms();
  EXPECT_EQ(h.run({"SET", "k", "v", "PX", std::to_string(room)}), kOk);  // the last that fits
  EXPECT_EQ(h.run({"PTTL", "k"}), ":" + std::to_string(room) + "\r\n");
  EXPECT_EQ(h.run({"SET", "k", "v", "PX", std::to_string(room + 1)}), kInvalidExpire);
  EXPECT_EQ(h.run({"SET", "k", "v", "EX", "9223372036854776"}), kInvalidExpire);  // * 1000 > max
}

TEST(StringCommands, SetChecksTheExpiryTimeBeforeNxAndXx) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v"}), kOk);
  EXPECT_EQ(h.run({"SET", "k", "v", "NX", "EX", "0"}), kInvalidExpire);  // not nil
}

// Spec edge case: duplicates in MGET k k.
TEST(StringCommands, MgetRepliesInArgumentOrder) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(h.run({"SET", "b", "2"}), kOk);
  EXPECT_EQ(h.run({"MGET", "b", "missing", "a", "b"}),
            "*4\r\n" + Bulk("2") + std::string(kNil) + Bulk("1") + Bulk("2"));
}

TEST(StringCommands, MsetSetsEveryPairLeftToRight) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "a", "old", "EX", "100"}), kOk);
  EXPECT_EQ(h.run({"MSET", "a", "1", "b", "2", "a", "3"}), kOk);
  EXPECT_EQ(h.run({"MGET", "a", "b"}), "*2\r\n" + Bulk("3") + Bulk("2"));
  EXPECT_EQ(h.run({"TTL", "a"}), ":-1\r\n");  // MSET drops the TTL, as SET does
}

// Spec edge case: MSET with an odd number of arguments.
TEST(StringCommands, MsetRejectsAKeyWithoutAValue) {
  CommandHarness h;
  constexpr std::string_view kArity = "-ERR wrong number of arguments for 'mset' command\r\n";
  EXPECT_EQ(h.run({"MSET", "a"}), kArity);            // caught by the arity check (-3)
  EXPECT_EQ(h.run({"MSET", "a", "1", "b"}), kArity);  // caught by the handler
  EXPECT_EQ(h.run({"DBSIZE"}), ":0\r\n");             // nothing was set
}

TEST(StringCommands, IncrAndDecrFamily) {
  CommandHarness h;
  EXPECT_EQ(h.run({"INCR", "n"}), ":1\r\n");  // a missing key counts as 0
  EXPECT_EQ(h.run({"INCRBY", "n", "41"}), ":42\r\n");
  EXPECT_EQ(h.run({"DECR", "n"}), ":41\r\n");
  EXPECT_EQ(h.run({"DECRBY", "n", "50"}), ":-9\r\n");
  EXPECT_EQ(h.run({"INCRBY", "n", "-1"}), ":-10\r\n");
  EXPECT_EQ(h.run({"DECRBY", "n", "-10"}), ":0\r\n");
  EXPECT_EQ(h.run({"GET", "n"}), Bulk("0"));  // stored as decimal text
  EXPECT_EQ(h.run({"DECR", "fresh"}), ":-1\r\n");
  EXPECT_EQ(h.run({"INCRBY", "zero", "0"}), ":0\r\n");
  EXPECT_EQ(h.run({"EXISTS", "zero"}), ":1\r\n");  // adding 0 still creates the key
}

// Spec M1 test and edge case: INCRBY overflow at +-2^63. The value stays as it was.
TEST(StringCommands, IncrbyRefusesToOverflow) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "max", "9223372036854775807"}), kOk);
  EXPECT_EQ(h.run({"INCR", "max"}), kOverflow);
  EXPECT_EQ(h.run({"INCRBY", "max", "1"}), kOverflow);
  EXPECT_EQ(h.run({"DECRBY", "max", "-1"}), kOverflow);
  EXPECT_EQ(h.run({"GET", "max"}), Bulk("9223372036854775807"));
  EXPECT_EQ(h.run({"SET", "min", "-9223372036854775808"}), kOk);
  EXPECT_EQ(h.run({"DECR", "min"}), kOverflow);
  EXPECT_EQ(h.run({"INCRBY", "min", "-1"}), kOverflow);
  EXPECT_EQ(h.run({"GET", "min"}), Bulk("-9223372036854775808"));
  // Both extremes are reachable without tripping the check.
  EXPECT_EQ(h.run({"INCRBY", "min", "9223372036854775807"}), ":-1\r\n");
  EXPECT_EQ(h.run({"INCRBY", "up", "9223372036854775807"}), ":9223372036854775807\r\n");
  EXPECT_EQ(h.run({"DECRBY", "down", "9223372036854775807"}), ":-9223372036854775807\r\n");
  EXPECT_EQ(h.run({"DECR", "down"}), ":-9223372036854775808\r\n");
}

TEST(StringCommands, DecrbyOfTheSmallestInt64IsRefused) {
  CommandHarness h;
  EXPECT_EQ(h.run({"DECRBY", "k", "-9223372036854775808"}), "-ERR decrement would overflow\r\n");
  EXPECT_EQ(h.run({"EXISTS", "k"}), ":0\r\n");
}

// Spec edge case: INCR on a non-integer value. Only the canonical spelling is an integer.
TEST(StringCommands, IncrRejectsValuesThatAreNotIntegers) {
  CommandHarness h;
  for (const std::string_view value :
       {"abc", "", "1.5", "007", "+5", " 5", "5 ", "-0", "9223372036854775808"}) {
    EXPECT_EQ(h.run({"SET", "k", value}), kOk);
    EXPECT_EQ(h.run({"INCR", "k"}), kNotInteger) << '"' << value << '"';
    EXPECT_EQ(h.run({"GET", "k"}), Bulk(value));  // unchanged
  }
}

TEST(StringCommands, IncrbyRejectsAnIncrementThatIsNotAnInteger) {
  CommandHarness h;
  EXPECT_EQ(h.run({"INCRBY", "k", "one"}), kNotInteger);
  EXPECT_EQ(h.run({"DECRBY", "k", "1.0"}), kNotInteger);
  EXPECT_EQ(h.run({"INCRBY", "k", "9223372036854775808"}), kNotInteger);
  EXPECT_EQ(h.run({"EXISTS", "k"}), ":0\r\n");
}

TEST(StringCommands, IncrKeepsTheTtl) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "n", "1", "EX", "100"}), kOk);
  EXPECT_EQ(h.run({"INCR", "n"}), ":2\r\n");
  EXPECT_EQ(h.run({"TTL", "n"}), ":100\r\n");
}

TEST(StringCommands, IncrOnAnExpiredKeyStartsAgainFromZero) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "n", "41", "PX", "10"}), kOk);
  h.clock().advance_ms(11);
  EXPECT_EQ(h.run({"INCR", "n"}), ":1\r\n");
  EXPECT_EQ(h.run({"TTL", "n"}), ":-1\r\n");
}

TEST(StringCommands, AppendCreatesOrExtendsAndKeepsTheTtl) {
  CommandHarness h;
  EXPECT_EQ(h.run({"APPEND", "k", "Hello"}), ":5\r\n");
  EXPECT_EQ(h.run({"EXPIRE", "k", "100"}), ":1\r\n");
  EXPECT_EQ(h.run({"APPEND", "k", " World"}), ":11\r\n");
  EXPECT_EQ(h.run({"APPEND", "k", ""}), ":11\r\n");
  EXPECT_EQ(h.run({"GET", "k"}), Bulk("Hello World"));
  EXPECT_EQ(h.run({"TTL", "k"}), ":100\r\n");
}

TEST(StringCommands, AppendStopsAtTheLargestBulkString) {
  CommandHarness h;
  constexpr std::size_t kLimit = coreshard::resp::kMaxBulkBytes;  // 64 MiB
  h.store().insert_or_assign("k", coreshard::store::Value{.bytes = std::string(kLimit - 1, 'x')});
  EXPECT_EQ(h.run({"APPEND", "k", "y"}), ":" + std::to_string(kLimit) + "\r\n");  // fits exactly
  EXPECT_EQ(h.run({"APPEND", "k", "z"}),
            "-ERR string exceeds maximum allowed size (proto-max-bulk-len)\r\n");
  EXPECT_EQ(h.run({"STRLEN", "k"}), ":" + std::to_string(kLimit) + "\r\n");
}

TEST(StringCommands, StrlenCountsBytes) {
  CommandHarness h;
  EXPECT_EQ(h.run({"STRLEN", "k"}), ":0\r\n");
  EXPECT_EQ(h.run({"SET", "k", std::string_view("a\0b", 3)}), kOk);
  EXPECT_EQ(h.run({"STRLEN", "k"}), ":3\r\n");
}

}  // namespace
