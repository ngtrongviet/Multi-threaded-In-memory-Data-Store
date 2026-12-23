// Routing in sn mode (spec M4 task 4): which shard owns a key, how multi-key commands split into
// per-shard parts, and how the parts' replies are gathered back into one.
#include "cmd/router.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "cmd/table.h"
#include "util/hash.h"

namespace {

using coreshard::cmd::Gather;
using coreshard::cmd::ShardId;

class RouterTest : public ::testing::Test {
 protected:
  const coreshard::cmd::CommandSpec& spec(std::string_view name) const {
    const coreshard::cmd::CommandSpec* found = table_.find(name);
    EXPECT_NE(found, nullptr) << name;
    return *found;
  }

  coreshard::cmd::CommandTable table_ = coreshard::cmd::make_command_table();
};

// The high half of XXH3, as M3's stripes: the low bits stay free for each shard's buckets (M5).
TEST(ShardOf, UsesTheHighHalfOfTheHash) {
  for (int i = 0; i < 1000; ++i) {
    const std::string key = "k" + std::to_string(i);
    for (const std::size_t shards : {1, 2, 3, 4, 7}) {
      EXPECT_EQ(coreshard::cmd::shard_of(key, shards), (coreshard::hash_key(key) >> 32U) % shards);
    }
  }
}

TEST(ShardOf, SpreadsKeysOverEveryShard) {
  std::vector<int> per_shard(4);
  for (int i = 0; i < 40'000; ++i) {
    ++per_shard[coreshard::cmd::shard_of("user:" + std::to_string(i), 4)];
  }
  const auto [fewest, most] = std::ranges::minmax(per_shard);
  EXPECT_GT(fewest, 9'500);  // 10,000 expected each; sigma is about 87
  EXPECT_LT(most, 10'500);
}

TEST_F(RouterTest, SplitsOnlyArgumentsThatFormWholeUnits) {
  EXPECT_TRUE(coreshard::cmd::splits_into_units(spec("mget"), 2));
  EXPECT_TRUE(coreshard::cmd::splits_into_units(spec("del"), 5));
  EXPECT_TRUE(coreshard::cmd::splits_into_units(spec("mset"), 5));   // MSET k v k v
  EXPECT_FALSE(coreshard::cmd::splits_into_units(spec("mset"), 4));  // MSET k v k: unpaired
  EXPECT_FALSE(coreshard::cmd::splits_into_units(spec("get"), 2)) << "not a multi-key command";
}

// Each part keeps its units whole (MSET's key with its value) and in argument order.
TEST_F(RouterTest, PartsHoldTheirShardsUnitsInArgumentOrder) {
  const std::vector<std::string_view> args{"MSET", "a", "1", "b", "2", "c", "3", "d", "4"};
  std::vector<ShardId> units;
  coreshard::cmd::unit_shards(spec("mset"), args, 4, units);
  ASSERT_EQ(units.size(), 4U);
  for (std::size_t u = 0; u < units.size(); ++u) {
    EXPECT_EQ(units[u], coreshard::cmd::shard_of(args[1 + 2 * u], 4));
  }
  for (ShardId shard = 0; shard < 4; ++shard) {
    std::vector<std::string_view> part;
    coreshard::cmd::for_each_part_arg(spec("mset"), args, units, shard,
                                      [&part](std::string_view arg) { part.push_back(arg); });
    ASSERT_FALSE(part.empty());
    EXPECT_EQ(part.front(), "MSET") << "the name as the client sent it";
    EXPECT_EQ(part.size() % 2, 1U) << "whole key-value pairs";
    for (std::size_t i = 1; i < part.size(); i += 2) {
      EXPECT_EQ(coreshard::cmd::shard_of(part[i], 4), shard);
    }
  }
  for (std::size_t u = 0; u < units.size(); ++u) {
    std::vector<std::string_view> part;
    coreshard::cmd::for_each_part_arg(spec("mset"), args, units, units[u],
                                      [&part](std::string_view arg) { part.push_back(arg); });
    const auto at = std::ranges::find(part, args[1 + 2 * u]);
    ASSERT_NE(at, part.end());
    EXPECT_EQ(*(at + 1), args[2 + 2 * u]) << "a key travels with its value";
  }
}

// MGET a b c with a and c on shard 0, b on shard 1: each part answers its keys in order; the
// gather puts the values back in the client's order. A value may contain "\r\n": the gather
// reads bulk lengths, never searches for line ends.
TEST(Gather, KeyOrderReassemblesValuesInArgumentOrder) {
  const std::vector<std::string> parts{"*2\r\n$1\r\na\r\n$-1\r\n", "*1\r\n$4\r\nb\r\nc\r\n"};
  const std::vector<ShardId> units{0, 1, 0};
  std::string reply;
  coreshard::cmd::gather(Gather::kKeyOrder, parts, units, reply);
  EXPECT_EQ(reply, "*3\r\n$1\r\na\r\n$4\r\nb\r\nc\r\n$-1\r\n");
}

TEST(Gather, SumAddsTheIntegersOfThePartsThatExist) {
  const std::vector<std::string> parts{":2\r\n", "", ":3\r\n", ":0\r\n"};
  std::string reply;
  coreshard::cmd::gather(Gather::kSum, parts, {}, reply);
  EXPECT_EQ(reply, ":5\r\n");
}

TEST(Gather, OkWhenEveryPartAcknowledged) {
  const std::vector<std::string> parts{"+OK\r\n", "", "+OK\r\n"};
  std::string reply;
  coreshard::cmd::gather(Gather::kOk, parts, {}, reply);
  EXPECT_EQ(reply, "+OK\r\n");
}

TEST(Gather, PassesOnTheFirstErrorInsteadOfCombining) {
  const std::vector<std::string> parts{":1\r\n", "-ERR first\r\n", "-ERR second\r\n"};
  std::string reply;
  coreshard::cmd::gather(Gather::kSum, parts, {}, reply);
  EXPECT_EQ(reply, "-ERR first\r\n");
}

#ifdef NDEBUG
// A malformed part is a bug, and debug builds assert. Release builds still mustn't send the
// client a broken reply.
TEST(Gather, ReleaseBuildsAnswerAMalformedPartWithAnError) {
  const std::vector<std::string> parts{"*2\r\n$1\r\na\r\n"};  // two values announced, one sent
  const std::vector<ShardId> units{0, 0};
  std::string reply;
  coreshard::cmd::gather(Gather::kKeyOrder, parts, units, reply);
  EXPECT_TRUE(reply.starts_with("-ERR internal error")) << reply;
}
#endif

// Every command that can span shards says how to gather, and every other one says it can't:
// check() enforces it, and the routing relies on it.
TEST_F(RouterTest, TheCommandTableSaysHowEachSplitCommandIsGathered) {
  EXPECT_EQ(spec("mget").gather, Gather::kKeyOrder);
  EXPECT_EQ(spec("mset").gather, Gather::kOk);
  EXPECT_EQ(spec("del").gather, Gather::kSum);
  EXPECT_EQ(spec("exists").gather, Gather::kSum);
  EXPECT_EQ(spec("dbsize").gather, Gather::kSum);
  EXPECT_EQ(spec("flushall").gather, Gather::kOk);
  for (const char* name : {"get", "set", "incr", "expire", "ttl", "ping", "quit", "info"}) {
    EXPECT_EQ(spec(name).gather, Gather::kNone) << name;
  }
}

}  // namespace
