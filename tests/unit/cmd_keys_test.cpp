// Key and keyspace commands, driven through the command table with a FakeClock.
#include <gtest/gtest.h>

#include <string_view>

#include "command_harness.h"

namespace {

using coreshard::test::CommandHarness;

constexpr std::string_view kOk = "+OK\r\n";
constexpr std::string_view kNotInteger = "-ERR value is not an integer or out of range\r\n";

// Spec edge case: duplicates in DEL k k. The second k is already gone.
TEST(KeyCommands, DelCountsTheKeysItRemoved) {
  CommandHarness h;
  EXPECT_EQ(h.run({"MSET", "a", "1", "b", "2"}), kOk);
  EXPECT_EQ(h.run({"DEL", "a", "missing"}), ":1\r\n");
  EXPECT_EQ(h.run({"DEL", "a"}), ":0\r\n");
  EXPECT_EQ(h.run({"DEL", "b", "b"}), ":1\r\n");
  EXPECT_EQ(h.run({"DBSIZE"}), ":0\r\n");
}

TEST(KeyCommands, DelDoesNotCountAnExpiredKey) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v", "PX", "10"}), kOk);
  h.clock().advance_ms(11);
  EXPECT_EQ(h.run({"DBSIZE"}), ":1\r\n");  // expired, but nothing has touched it yet
  EXPECT_EQ(h.run({"DEL", "k"}), ":0\r\n");
  EXPECT_EQ(h.run({"DBSIZE"}), ":0\r\n");  // the DEL removed it all the same
}

// Spec edge case: duplicates in EXISTS k k count each time.
TEST(KeyCommands, ExistsCountsEveryArgument) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v"}), kOk);
  EXPECT_EQ(h.run({"EXISTS", "k"}), ":1\r\n");
  EXPECT_EQ(h.run({"EXISTS", "missing"}), ":0\r\n");
  EXPECT_EQ(h.run({"EXISTS", "k", "k", "missing"}), ":2\r\n");
}

TEST(KeyCommands, ExpireAndPexpireSetATtl) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v"}), kOk);
  EXPECT_EQ(h.run({"EXPIRE", "k", "10"}), ":1\r\n");
  EXPECT_EQ(h.run({"TTL", "k"}), ":10\r\n");
  EXPECT_EQ(h.run({"PTTL", "k"}), ":10000\r\n");
  EXPECT_EQ(h.run({"PEXPIRE", "k", "2500"}), ":1\r\n");  // replaces the earlier TTL
  EXPECT_EQ(h.run({"PTTL", "k"}), ":2500\r\n");
  h.clock().advance_ms(2500);
  EXPECT_EQ(h.run({"GET", "k"}), "$1\r\nv\r\n");  // alive at exactly its expiry time
  h.clock().advance_ms(1);
  EXPECT_EQ(h.run({"GET", "k"}), "$-1\r\n");
}

TEST(KeyCommands, ExpireOnAMissingKeyReturnsZero) {
  CommandHarness h;
  EXPECT_EQ(h.run({"EXPIRE", "missing", "10"}), ":0\r\n");
  EXPECT_EQ(h.run({"PEXPIRE", "missing", "-10"}), ":0\r\n");
  EXPECT_EQ(h.run({"DBSIZE"}), ":0\r\n");
}

// Spec edge case: a negative EXPIRE deletes the key. So does any deadline that is already due,
// including now itself.
TEST(KeyCommands, ExpireWithADeadlineAlreadyDueDeletesTheKey) {
  CommandHarness h;
  for (const std::string_view command : {"EXPIRE", "PEXPIRE"}) {
    for (const std::string_view amount : {"-1", "0", "-9223372036854775"}) {
      EXPECT_EQ(h.run({"SET", "k", "v"}), kOk);
      EXPECT_EQ(h.run({command, "k", amount}), ":1\r\n") << command << ' ' << amount;
      EXPECT_EQ(h.run({"DBSIZE"}), ":0\r\n");  // deleted, not merely expired
    }
  }
}

TEST(KeyCommands, ExpireRejectsBadAmounts) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v"}), kOk);
  EXPECT_EQ(h.run({"EXPIRE", "k", "ten"}), kNotInteger);
  EXPECT_EQ(h.run({"EXPIRE", "k", "1.5"}), kNotInteger);
  EXPECT_EQ(h.run({"EXPIRE", "missing", "x"}), kNotInteger);  // the amount is checked first
  EXPECT_EQ(h.run({"EXPIRE", "k", "9223372036854776"}),
            "-ERR invalid expire time in 'expire' command\r\n");
  EXPECT_EQ(h.run({"EXPIRE", "k", "-9223372036854776"}),
            "-ERR invalid expire time in 'expire' command\r\n");
  EXPECT_EQ(h.run({"PEXPIRE", "k", "9223372036854775807"}),
            "-ERR invalid expire time in 'pexpire' command\r\n");
  EXPECT_EQ(h.run({"EXPIRE", "k", "10", "NX"}),
            "-ERR wrong number of arguments for 'expire' command\r\n");  // Redis 7 options
  EXPECT_EQ(h.run({"TTL", "k"}), ":-1\r\n");                             // untouched
}

// Spec edge case: TTL is -1 for a key without expiry and -2 for a missing key.
TEST(KeyCommands, TtlIsMinusTwoWhenMissingAndMinusOneWithoutExpiry) {
  CommandHarness h;
  EXPECT_EQ(h.run({"TTL", "k"}), ":-2\r\n");
  EXPECT_EQ(h.run({"PTTL", "k"}), ":-2\r\n");
  EXPECT_EQ(h.run({"SET", "k", "v"}), kOk);
  EXPECT_EQ(h.run({"TTL", "k"}), ":-1\r\n");
  EXPECT_EQ(h.run({"PTTL", "k"}), ":-1\r\n");
}

TEST(KeyCommands, TtlRoundsToTheNearestSecond) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v", "PX", "1499"}), kOk);
  EXPECT_EQ(h.run({"TTL", "k"}), ":1\r\n");
  EXPECT_EQ(h.run({"PEXPIRE", "k", "1500"}), ":1\r\n");
  EXPECT_EQ(h.run({"TTL", "k"}), ":2\r\n");
  EXPECT_EQ(h.run({"PEXPIRE", "k", "499"}), ":1\r\n");
  EXPECT_EQ(h.run({"TTL", "k"}), ":0\r\n");
  h.clock().advance_ms(499);  // exactly at the expiry time: alive, with nothing left
  EXPECT_EQ(h.run({"PTTL", "k"}), ":0\r\n");
  EXPECT_EQ(h.run({"TTL", "k"}), ":0\r\n");
  h.clock().advance_ms(1);
  EXPECT_EQ(h.run({"TTL", "k"}), ":-2\r\n");
}

// Spec edge case: PERSIST on a key without a TTL returns 0.
TEST(KeyCommands, PersistRemovesATtl) {
  CommandHarness h;
  EXPECT_EQ(h.run({"PERSIST", "missing"}), ":0\r\n");
  EXPECT_EQ(h.run({"SET", "k", "v"}), kOk);
  EXPECT_EQ(h.run({"PERSIST", "k"}), ":0\r\n");
  EXPECT_EQ(h.run({"EXPIRE", "k", "10"}), ":1\r\n");
  EXPECT_EQ(h.run({"PERSIST", "k"}), ":1\r\n");
  EXPECT_EQ(h.run({"TTL", "k"}), ":-1\r\n");
  h.clock().advance_ms(60'000);
  EXPECT_EQ(h.run({"GET", "k"}), "$1\r\nv\r\n");
}

TEST(KeyCommands, DbsizeAndFlushall) {
  CommandHarness h;
  EXPECT_EQ(h.run({"DBSIZE"}), ":0\r\n");
  EXPECT_EQ(h.run({"MSET", "a", "1", "b", "2", "c", "3"}), kOk);
  EXPECT_EQ(h.run({"DBSIZE"}), ":3\r\n");
  EXPECT_EQ(h.run({"FLUSHALL"}), kOk);
  EXPECT_EQ(h.run({"DBSIZE"}), ":0\r\n");
  EXPECT_EQ(h.run({"GET", "a"}), "$-1\r\n");
  EXPECT_EQ(h.run({"FLUSHALL", "ASYNC"}),
            "-ERR wrong number of arguments for 'flushall' command\r\n");  // outside the scope
}

}  // namespace
