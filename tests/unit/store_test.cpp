#include "store/store.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace {

using coreshard::store::Entry;
using coreshard::store::kNoExpiry;
using coreshard::store::Store;

constexpr std::int64_t kNow = 1'700'000'000'000;  // any realistic Unix time in milliseconds

TEST(Store, MissingKeyIsNotFound) {
  Store store;
  EXPECT_EQ(store.find("k", kNow), nullptr);
  EXPECT_FALSE(store.erase("k", kNow));
  EXPECT_EQ(store.size(), 0U);
}

TEST(Store, FindsWhatWasInserted) {
  Store store;
  store.insert_or_assign("k", "v", kNoExpiry);
  const Entry* entry = store.find("k", kNow);
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->key(), "k");
  EXPECT_EQ(entry->value(), "v");
  EXPECT_EQ(entry->expire_at_ms(), kNoExpiry);
  EXPECT_EQ(store.size(), 1U);
}

TEST(Store, KeysAndValuesAreBinarySafe) {
  Store store;
  const std::string key("a\0b\r\n", 5);
  const std::string bytes("\0\r\n\xff", 4);
  store.insert_or_assign(key, bytes, kNoExpiry);
  const Entry* entry = store.find(key, kNow);
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->value(), bytes);
  EXPECT_EQ(store.find("a", kNow), nullptr);  // the key doesn't end at its NUL
}

TEST(Store, EmptyKeyAndEmptyValueAreOrdinary) {
  Store store;
  store.insert_or_assign("", "", kNoExpiry);
  const Entry* entry = store.find("", kNow);
  ASSERT_NE(entry, nullptr);
  EXPECT_TRUE(entry->value().empty());
}

TEST(Store, InsertOrAssignReplacesTheBytesAndTheExpiry) {
  Store store;
  store.insert_or_assign("k", "old", kNow + 1000);
  store.insert_or_assign("k", "new", kNoExpiry);
  const Entry* entry = store.find("k", kNow);
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->value(), "new");
  EXPECT_EQ(entry->expire_at_ms(), kNoExpiry);  // as SET drops a TTL
  EXPECT_EQ(store.size(), 1U);
  EXPECT_EQ(store.keys_with_expiry(), 0U);
}

TEST(Store, KeyLivesThroughItsExpiryTimeAndIsGoneOneMillisecondLater) {
  // The spec's edge case "expiry at exactly now == expire_at". Redis keeps a key until the clock
  // passes its expiry time (keyIsExpired returns now > when), and so does coreshard.
  Store store;
  store.insert_or_assign("k", "v", kNow);
  EXPECT_NE(store.find("k", kNow - 1), nullptr);
  EXPECT_NE(store.find("k", kNow), nullptr);
  EXPECT_EQ(store.find("k", kNow + 1), nullptr);
  EXPECT_EQ(store.size(), 0U);  // the access that found it expired deleted it
}

TEST(Store, ExpiredKeyCountsUntilAnAccessOrActiveExpiryReachesIt) {
  // An expired key keeps its memory and counts in size() until an access or active expiry
  // (expiry_test.cpp) reaches it, as in Redis's DBSIZE.
  Store store;
  store.insert_or_assign("k", "v", kNow);
  EXPECT_EQ(store.size(), 1U);
  EXPECT_EQ(store.find("k", kNow + 1), nullptr);
  EXPECT_EQ(store.size(), 0U);
}

TEST(Store, EraseReportsOnlyLiveKeys) {
  Store store;
  store.insert_or_assign("live", "v", kNoExpiry);
  store.insert_or_assign("expired", "v", kNow - 1);
  EXPECT_TRUE(store.erase("live", kNow));
  EXPECT_FALSE(store.erase("live", kNow));     // already gone
  EXPECT_FALSE(store.erase("expired", kNow));  // DEL counts an expired key as missing
  EXPECT_EQ(store.size(), 0U);                 // but it was removed all the same
  EXPECT_EQ(store.keys_with_expiry(), 0U);
}

TEST(Store, ChangesThroughFindKeepTheExpiry) {
  // INCR and APPEND edit a value in place, and the key keeps its TTL.
  Store store;
  store.insert_or_assign("n", "1", kNow + 1000);
  Entry* entry = store.find("n", kNow);
  ASSERT_NE(entry, nullptr);
  entry->value() = "2";
  const Entry* again = store.find("n", kNow);
  ASSERT_NE(again, nullptr);
  EXPECT_EQ(again->value(), "2");
  EXPECT_EQ(again->expire_at_ms(), kNow + 1000);
}

TEST(Store, SetExpiryChangesOrRemovesTheExpiryTime) {
  // EXPIRE and PERSIST go through set_expiry(), which keeps the heap and the count in step.
  Store store;
  Entry& entry = store.insert_or_assign("k", "v", kNoExpiry);
  store.set_expiry(entry, kNow + 10);
  EXPECT_EQ(entry.expire_at_ms(), kNow + 10);
  EXPECT_EQ(store.keys_with_expiry(), 1U);
  EXPECT_EQ(store.find("k", kNow + 11), nullptr);  // expires at the new time
  Entry& again = store.insert_or_assign("k", "v", kNow + 10);
  store.set_expiry(again, kNoExpiry);
  EXPECT_EQ(store.keys_with_expiry(), 0U);
  EXPECT_NE(store.find("k", kNow + 11), nullptr);  // PERSIST: never expires now
}

TEST(Store, NegativeExpiryMeansNone) {
  // kNoExpiry is -1; like Redis, the store reads any negative expiry time as "never expires".
  Store store;
  store.insert_or_assign("a", "v", kNoExpiry);
  store.insert_or_assign("b", "v", -5);
  constexpr std::int64_t kEndOfTime = std::numeric_limits<std::int64_t>::max();
  EXPECT_NE(store.find("a", kEndOfTime), nullptr);
  EXPECT_NE(store.find("b", kEndOfTime), nullptr);
  EXPECT_EQ(store.keys_with_expiry(), 0U);
}

TEST(Store, ClearRemovesEveryKey) {
  Store store;
  for (const std::string_view key : {"a", "b", "c"}) {
    store.insert_or_assign(key, "v", kNow + 1000);
  }
  store.clear();
  EXPECT_EQ(store.size(), 0U);
  EXPECT_EQ(store.expiry_items(), 0U);
  EXPECT_EQ(store.keys_with_expiry(), 0U);
  EXPECT_EQ(store.find("a", kNow), nullptr);
  store.insert_or_assign("a", "v", kNoExpiry);
  EXPECT_EQ(store.size(), 1U);
}

TEST(Store, HoldsManyKeys) {
  constexpr int kKeys = 100'000;
  Store store;
  for (int i = 0; i < kKeys; ++i) {
    store.insert_or_assign("key:" + std::to_string(i), std::to_string(i), kNoExpiry);
  }
  EXPECT_EQ(store.size(), std::size_t{kKeys});
  for (int i = 0; i < kKeys; i += 2) {
    ASSERT_TRUE(store.erase("key:" + std::to_string(i), kNow)) << i;
  }
  EXPECT_EQ(store.size(), std::size_t{kKeys / 2});
  for (int i = 0; i < kKeys; ++i) {
    const Entry* entry = store.find("key:" + std::to_string(i), kNow);
    if (i % 2 == 0) {
      ASSERT_EQ(entry, nullptr) << i;
    } else {
      ASSERT_NE(entry, nullptr) << i;
      ASSERT_EQ(entry->value(), std::to_string(i));
    }
  }
}

TEST(Store, LooksUpAViewIntoAnyBuffer) {
  // A parsed command's arguments are views into the connection's input buffer. Looking one up
  // needs no std::string.
  Store store;
  store.insert_or_assign("key", "v", kNoExpiry);
  const std::string_view input = "*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n";
  EXPECT_NE(store.find(input.substr(17, 3), kNow), nullptr);
}

}  // namespace
