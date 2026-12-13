#include "store/store.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace {

using coreshard::store::kNoExpiry;
using coreshard::store::Store;
using coreshard::store::Value;

constexpr std::int64_t kNow = 1'700'000'000'000;  // any realistic Unix time in milliseconds

TEST(Store, MissingKeyIsNotFound) {
  Store store;
  EXPECT_EQ(store.find("k", kNow), nullptr);
  EXPECT_FALSE(store.erase("k", kNow));
  EXPECT_EQ(store.size(), 0U);
}

TEST(Store, FindsWhatWasInserted) {
  Store store;
  store.insert_or_assign("k", Value{.bytes = "v"});
  const Value* value = store.find("k", kNow);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->bytes, "v");
  EXPECT_EQ(value->expire_at_ms, kNoExpiry);
  EXPECT_EQ(store.size(), 1U);
}

TEST(Store, KeysAndValuesAreBinarySafe) {
  Store store;
  const std::string key("a\0b\r\n", 5);
  const std::string bytes("\0\r\n\xff", 4);
  store.insert_or_assign(key, Value{.bytes = bytes});
  const Value* value = store.find(key, kNow);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->bytes, bytes);
  EXPECT_EQ(store.find("a", kNow), nullptr);  // the key doesn't end at its NUL
}

TEST(Store, EmptyKeyAndEmptyValueAreOrdinary) {
  Store store;
  store.insert_or_assign("", Value{});
  const Value* value = store.find("", kNow);
  ASSERT_NE(value, nullptr);
  EXPECT_TRUE(value->bytes.empty());
}

TEST(Store, InsertOrAssignReplacesTheBytesAndTheExpiry) {
  Store store;
  store.insert_or_assign("k", Value{.bytes = "old", .expire_at_ms = kNow + 1000});
  store.insert_or_assign("k", Value{.bytes = "new"});
  const Value* value = store.find("k", kNow);
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->bytes, "new");
  EXPECT_EQ(value->expire_at_ms, kNoExpiry);  // as SET drops a TTL
  EXPECT_EQ(store.size(), 1U);
}

TEST(Store, KeyLivesThroughItsExpiryTimeAndIsGoneOneMillisecondLater) {
  // The spec's edge case "expiry at exactly now == expire_at". Redis keeps a key until the clock
  // passes its expiry time (keyIsExpired returns now > when), and so does coreshard.
  Store store;
  store.insert_or_assign("k", Value{.bytes = "v", .expire_at_ms = kNow});
  EXPECT_NE(store.find("k", kNow - 1), nullptr);
  EXPECT_NE(store.find("k", kNow), nullptr);
  EXPECT_EQ(store.find("k", kNow + 1), nullptr);
  EXPECT_EQ(store.size(), 0U);  // the access that found it expired deleted it
}

TEST(Store, ExpiredKeyCountsUntilSomethingTouchesIt) {
  // With lazy expiry alone, an expired key keeps its memory and counts in size() until an access
  // reaches it, as in Redis's DBSIZE until its expiry gets to the key. M5 adds active expiry.
  Store store;
  store.insert_or_assign("k", Value{.bytes = "v", .expire_at_ms = kNow});
  EXPECT_EQ(store.size(), 1U);
  EXPECT_EQ(store.find("k", kNow + 1), nullptr);
  EXPECT_EQ(store.size(), 0U);
}

TEST(Store, EraseReportsOnlyLiveKeys) {
  Store store;
  store.insert_or_assign("live", Value{.bytes = "v"});
  store.insert_or_assign("expired", Value{.bytes = "v", .expire_at_ms = kNow - 1});
  EXPECT_TRUE(store.erase("live", kNow));
  EXPECT_FALSE(store.erase("live", kNow));     // already gone
  EXPECT_FALSE(store.erase("expired", kNow));  // DEL counts an expired key as missing
  EXPECT_EQ(store.size(), 0U);                 // but it was removed all the same
}

TEST(Store, ChangesThroughFindKeepTheExpiry) {
  // INCR and APPEND edit a value in place, and the key keeps its TTL.
  Store store;
  store.insert_or_assign("n", Value{.bytes = "1", .expire_at_ms = kNow + 1000});
  Value* value = store.find("n", kNow);
  ASSERT_NE(value, nullptr);
  value->bytes = "2";
  const Value* again = store.find("n", kNow);
  ASSERT_NE(again, nullptr);
  EXPECT_EQ(again->bytes, "2");
  EXPECT_EQ(again->expire_at_ms, kNow + 1000);
}

TEST(Store, NegativeExpiryMeansNone) {
  // kNoExpiry is -1; like Redis, the store reads any negative expiry time as "never expires".
  Store store;
  store.insert_or_assign("a", Value{.bytes = "v", .expire_at_ms = kNoExpiry});
  store.insert_or_assign("b", Value{.bytes = "v", .expire_at_ms = -5});
  constexpr std::int64_t kEndOfTime = std::numeric_limits<std::int64_t>::max();
  EXPECT_NE(store.find("a", kEndOfTime), nullptr);
  EXPECT_NE(store.find("b", kEndOfTime), nullptr);
}

TEST(Store, ClearRemovesEveryKey) {
  Store store;
  for (const std::string_view key : {"a", "b", "c"}) {
    store.insert_or_assign(key, Value{.bytes = "v"});
  }
  store.clear();
  EXPECT_EQ(store.size(), 0U);
  EXPECT_EQ(store.find("a", kNow), nullptr);
  store.insert_or_assign("a", Value{.bytes = "v"});
  EXPECT_EQ(store.size(), 1U);
}

TEST(Store, HoldsManyKeys) {
  constexpr int kKeys = 100'000;
  Store store;
  for (int i = 0; i < kKeys; ++i) {
    store.insert_or_assign("key:" + std::to_string(i), Value{.bytes = std::to_string(i)});
  }
  EXPECT_EQ(store.size(), std::size_t{kKeys});
  for (int i = 0; i < kKeys; i += 2) {
    ASSERT_TRUE(store.erase("key:" + std::to_string(i), kNow)) << i;
  }
  EXPECT_EQ(store.size(), std::size_t{kKeys / 2});
  for (int i = 0; i < kKeys; ++i) {
    const Value* value = store.find("key:" + std::to_string(i), kNow);
    if (i % 2 == 0) {
      ASSERT_EQ(value, nullptr) << i;
    } else {
      ASSERT_NE(value, nullptr) << i;
      ASSERT_EQ(value->bytes, std::to_string(i));
    }
  }
}

TEST(Store, LooksUpAViewIntoAnyBuffer) {
  // A parsed command's arguments are views into the connection's input buffer. Looking one up
  // needs no std::string: this compiles only because the table's lookup is heterogeneous.
  Store store;
  store.insert_or_assign("key", Value{.bytes = "v"});
  const std::string_view input = "*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n";
  EXPECT_NE(store.find(input.substr(17, 3), kNow), nullptr);
}

}  // namespace
