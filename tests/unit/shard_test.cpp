// ShardKeyspace (invariant 1): in sn mode only shard i touches Store i, and only for keys it
// owns. Debug builds, which the asan and tsan presets are, check both on every access.
#include "server/shard.h"

#include <gtest/gtest.h>

#include <string>
#include <thread>

#include "cmd/router.h"
#include "store/expiry.h"

namespace {

using coreshard::server::ShardKeyspace;
using coreshard::store::kNoExpiry;

// A key that shard `shard` of `shards` owns, or doesn't own.
std::string key_on(coreshard::cmd::ShardId shard, std::size_t shards, bool owned) {
  for (int i = 0;; ++i) {
    std::string key = "key" + std::to_string(i);
    if ((coreshard::cmd::shard_of(key, shards) == shard) == owned) {
      return key;
    }
  }
}

TEST(ShardKeyspace, StoresTheKeysItsShardOwns) {
  ShardKeyspace keys(1, 4);
  const std::string mine = key_on(1, 4, true);
  keys.insert_or_assign(mine, "v", kNoExpiry);
  ASSERT_NE(keys.find(mine, 0), nullptr);
  EXPECT_EQ(keys.find(mine, 0)->value(), "v");
  EXPECT_EQ(keys.size(), 1U);
  EXPECT_TRUE(keys.erase(mine, 0));
  keys.clear();
  EXPECT_EQ(keys.size(), 0U);
}

TEST(ShardKeyspaceDeathTest, AssertsOnAKeyAnotherShardOwns) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");  // re-executes the binary: safe under TSan
  ShardKeyspace keys(0, 4);
  EXPECT_DEBUG_DEATH(static_cast<void>(keys.find(key_on(0, 4, false), 0)), "doesn't own");
}

TEST(ShardKeyspaceDeathTest, AssertsWhenASecondThreadTouchesIt) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  ShardKeyspace keys(0, 1);
  keys.insert_or_assign("k", "", kNoExpiry);  // this thread is the owner from now on
  EXPECT_DEBUG_DEATH(std::thread([&keys] { static_cast<void>(keys.size()); }).join(),
                     "another thread");
}

}  // namespace
