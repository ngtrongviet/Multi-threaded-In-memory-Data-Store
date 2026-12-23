// The expiry heap and active expiry (spec M5 tasks 5 and 6), with a FakeClock.
#include "store/expiry.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "store/dict.h"
#include "store/store.h"
#include "util/clock.h"

namespace {

using coreshard::FakeClock;
using coreshard::store::Deadline;
using coreshard::store::Entry;
using coreshard::store::ExpiryHeap;
using coreshard::store::ExpiryItem;
using coreshard::store::kNoExpiry;
using coreshard::store::Store;

constexpr Deadline kNever = Deadline::max();

#if defined(__SANITIZE_THREAD__)
constexpr bool kUnderTsan = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
constexpr bool kUnderTsan = true;
#else
constexpr bool kUnderTsan = false;
#endif
#else
constexpr bool kUnderTsan = false;
#endif

TEST(ExpiryHeap, PopsDeadlinesEarliestFirst) {
  ExpiryHeap heap;
  std::mt19937_64 random(7);
  for (std::uint64_t i = 0; i < 10'000; ++i) {
    heap.push(static_cast<std::int64_t>(random() % 1'000'000), "k" + std::to_string(i), i);
  }
  std::int64_t last = -1;
  while (!heap.empty()) {
    ASSERT_GE(heap.top().expire_at_ms, last);
    last = heap.pop().expire_at_ms;
  }
}

TEST(ExpiryHeap, RebuildKeepsTheChosenItemsInOrder) {
  ExpiryHeap heap;
  for (std::uint64_t i = 0; i < 1'000; ++i) {
    heap.push(static_cast<std::int64_t>((i * 7919) % 1'000), "k" + std::to_string(i), i);
  }
  heap.rebuild([](const ExpiryItem& item) { return item.ttl_version % 3 == 0; });
  EXPECT_EQ(heap.size(), 334U);
  std::int64_t last = -1;
  while (!heap.empty()) {
    const ExpiryItem item = heap.pop();
    ASSERT_EQ(item.ttl_version % 3, 0U);
    ASSERT_GE(item.expire_at_ms, last);
    last = item.expire_at_ms;
  }
}

// 100,000 keys: a tenth without an expiry time, the rest with a random one up to 20 s ahead.
struct Keys {
  std::vector<std::string> names;
  std::vector<std::int64_t> expire_at_ms;

  Keys(Store& store, std::int64_t now_ms) {
    std::mt19937_64 random(2026);
    for (std::size_t i = 0; i < 100'000; ++i) {
      names.push_back("key:" + std::to_string(i));
      const std::int64_t at =
          i % 10 == 0 ? kNoExpiry : now_ms + 1 + static_cast<std::int64_t>(random() % 20'000);
      expire_at_ms.push_back(at);
      store.insert_or_assign(names.back(), "v", at);
    }
  }

  [[nodiscard]] std::size_t live_at(std::int64_t now_ms) const {
    std::size_t live = 0;
    for (const std::int64_t at : expire_at_ms) {
      live += coreshard::store::expired(at, now_ms) ? 0 : 1;
    }
    return live;
  }
};

// Spec M5 tests: 100,000 keys with random TTLs and a clock advanced in steps. After every step no
// expired key is visible and every live key is. This store has no active expiry: each find()
// meets an expired key first and deletes it on the spot (lazy expiry).
TEST(Expiry, EveryKeyIsVisibleExactlyUntilItExpires) {
  FakeClock clock;
  Store store;
  const Keys keys(store, clock.now_ms());
  for (int step = 0; step < 22; ++step) {
    clock.advance_ms(1'000);
    for (std::size_t i = 0; i < keys.names.size(); ++i) {
      const bool live = !coreshard::store::expired(keys.expire_at_ms[i], clock.now_ms());
      ASSERT_EQ(store.find(keys.names[i], clock.now_ms()) != nullptr, live)
          << keys.names[i] << " at step " << step;
    }
    ASSERT_EQ(store.size(), keys.live_at(clock.now_ms()));
  }
  EXPECT_EQ(store.size(), 10'000U);  // the keys without an expiry time
  EXPECT_EQ(store.keys_with_expiry(), 0U);
}

// The same keys, but nothing reads them: active expiry alone must delete each expired key, and
// only those, at every step.
TEST(Expiry, ActiveExpiryDeletesExpiredKeysThatNothingReads) {
  FakeClock clock;
  Store store;
  const Keys keys(store, clock.now_ms());
  for (int step = 0; step < 22; ++step) {
    clock.advance_ms(1'000);
    EXPECT_FALSE(store.expire_due(clock.now_ms(), kNever));
    ASSERT_EQ(store.size(), keys.live_at(clock.now_ms())) << "step " << step;
    if (const auto next = store.next_expiry_ms()) {
      EXPECT_GE(*next, clock.now_ms());  // nothing due is left behind
    }
  }
  EXPECT_EQ(store.size(), 10'000U);
  EXPECT_EQ(store.expiry_items(), 0U);
  for (std::size_t i = 0; i < keys.names.size(); i += 10) {
    EXPECT_NE(store.find(keys.names[i], clock.now_ms()), nullptr);
  }
}

// Spec M5 tests: under constant TTL churn, the heap stays bounded. Each change pushes an item and
// leaves the previous one stale; the rebuild at "more than half stale" caps the heap at twice the
// keys that have a TTL.
TEST(Expiry, TheHeapStaysBoundedUnderTtlChurn) {
  constexpr std::size_t kKeys = 1'000;
  const std::size_t changes = kUnderTsan ? 200'000 : 1'000'000;
  FakeClock clock;
  Store store;
  std::vector<std::string> names;
  for (std::size_t i = 0; i < kKeys; ++i) {
    names.push_back("key:" + std::to_string(i));
    store.insert_or_assign(names.back(), "v", clock.now_ms() + 1'000'000);
  }
  std::mt19937_64 random(99);
  std::size_t largest = 0;
  for (std::size_t i = 0; i < changes; ++i) {
    const std::string& name = names[random() % kKeys];
    switch (random() % 8) {
      case 0:  // SET without EX: no TTL
        store.insert_or_assign(name, "v", kNoExpiry);
        break;
      case 1:  // SET ... PX: a new value and TTL
        store.insert_or_assign(
            name, "v", clock.now_ms() + 1 + static_cast<std::int64_t>(random() % 1'000'000));
        break;
      case 2:  // DEL
        store.erase(name, clock.now_ms());
        break;
      default:  // EXPIRE, on a key that exists
        if (Entry* const entry = store.find(name, clock.now_ms()); entry != nullptr) {
          store.set_expiry(*entry,
                           clock.now_ms() + 1 + static_cast<std::int64_t>(random() % 1'000'000));
        }
    }
    ASSERT_LE(store.expiry_items(), 2 * store.keys_with_expiry()) << "change " << i;
    largest = std::max(largest, store.expiry_items());
  }
  EXPECT_LE(largest, 2 * kKeys);
  // The heap still knows every current deadline: past them all, active expiry leaves only the keys
  // without one.
  clock.advance_ms(2'000'000);
  EXPECT_FALSE(store.expire_due(clock.now_ms(), kNever));
  EXPECT_EQ(store.keys_with_expiry(), 0U);
  EXPECT_EQ(store.expiry_items(), 0U);
  for (const std::string& name : names) {
    const Entry* const entry = store.find(name, clock.now_ms());
    if (entry != nullptr) {
      EXPECT_EQ(entry->expire_at_ms(), kNoExpiry) << name;
    }
  }
}

// The ABA case of lazy invalidation: a key deleted and set again must not inherit its old
// deadline. Its old heap item still names the key; the version tells them apart.
TEST(Expiry, ARecreatedKeyIgnoresTheDeadlineOfTheOldOne) {
  FakeClock clock;
  Store store;
  const std::int64_t now = clock.now_ms();
  // Other keys with deadlines keep the heap from being rebuilt, so the old key's item stays.
  for (int i = 0; i < 10; ++i) {
    store.insert_or_assign("other:" + std::to_string(i), "v", now + 1'000'000);
  }
  store.insert_or_assign("k", "old", now + 10);
  ASSERT_TRUE(store.erase("k", now));
  store.insert_or_assign("k", "new", now + 100);
  ASSERT_EQ(store.expiry_items(), 12U);  // the old key's item for +10 is among them, stale
  clock.advance_ms(11);
  EXPECT_FALSE(store.expire_due(clock.now_ms(), kNever));
  const Entry* const entry = store.find("k", clock.now_ms());
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->value(), "new");
  clock.advance_ms(100);
  store.expire_due(clock.now_ms(), kNever);
  EXPECT_EQ(store.find("k", clock.now_ms()), nullptr);
  EXPECT_EQ(store.size(), 10U);
}

TEST(Expiry, AnExtendedTtlOutlivesTheOldDeadline) {
  FakeClock clock;
  Store store;
  Entry& entry = store.insert_or_assign("k", "v", clock.now_ms() + 10);
  store.set_expiry(entry, clock.now_ms() + 1'000);
  clock.advance_ms(11);
  store.expire_due(clock.now_ms(), kNever);
  EXPECT_EQ(store.size(), 1U);  // the item for +10 was stale
  clock.advance_ms(1'000);
  store.expire_due(clock.now_ms(), kNever);
  EXPECT_EQ(store.size(), 0U);
}

TEST(Expiry, PersistTakesAKeyOutOfActiveExpiry) {
  FakeClock clock;
  Store store;
  Entry& entry = store.insert_or_assign("k", "v", clock.now_ms() + 10);
  store.set_expiry(entry, kNoExpiry);
  EXPECT_EQ(store.keys_with_expiry(), 0U);
  EXPECT_EQ(store.expiry_items(), 0U);  // one stale item of one: rebuilt away at once
  clock.advance_ms(1'000);
  store.expire_due(clock.now_ms(), kNever);
  EXPECT_EQ(store.size(), 1U);
}

TEST(Expiry, ExpireDueStopsAtItsDeadlineAndCarriesOnNextTime) {
  FakeClock clock;
  Store store;
  for (int i = 0; i < 10'000; ++i) {
    store.insert_or_assign("k" + std::to_string(i), "v", clock.now_ms() + 5);
  }
  clock.advance_ms(6);
  // A deadline already past: it deletes a few keys, checks the time, and stops.
  EXPECT_TRUE(store.expire_due(clock.now_ms(), std::chrono::steady_clock::now()));
  EXPECT_LT(store.size(), 10'000U);
  EXPECT_GT(store.size(), 9'900U);
  EXPECT_FALSE(store.expire_due(clock.now_ms(), kNever));
  EXPECT_EQ(store.size(), 0U);
}

TEST(Expiry, NextExpiryIsTheEarliestDeadline) {
  FakeClock clock;
  Store store;
  EXPECT_EQ(store.next_expiry_ms(), std::nullopt);
  store.insert_or_assign("late", "v", clock.now_ms() + 500);
  store.insert_or_assign("soon", "v", clock.now_ms() + 50);
  store.insert_or_assign("never", "v", kNoExpiry);
  EXPECT_EQ(store.next_expiry_ms(), clock.now_ms() + 50);
  clock.advance_ms(51);
  store.expire_due(clock.now_ms(), kNever);
  EXPECT_EQ(store.next_expiry_ms(), clock.now_ms() - 51 + 500);
}

TEST(Expiry, AKeyAliveAtItsExpiryTimeIsNotDeletedThen) {
  FakeClock clock;
  Store store;
  store.insert_or_assign("k", "v", clock.now_ms() + 10);
  clock.advance_ms(10);  // exactly the expiry time: still alive, as in Redis
  store.expire_due(clock.now_ms(), kNever);
  EXPECT_EQ(store.size(), 1U);
  clock.advance_ms(1);
  store.expire_due(clock.now_ms(), kNever);
  EXPECT_EQ(store.size(), 0U);
}

TEST(Expiry, TheStoreFinishesItsRehashWhenGivenTime) {
  Store store;
  for (int i = 0; i < 1'025; ++i) {  // 1,024 keys fill 1,024 buckets; the next starts a rehash
    store.insert_or_assign("k" + std::to_string(i), "v", kNoExpiry);
  }
  ASSERT_TRUE(store.rehashing());
  EXPECT_FALSE(store.rehash_until(kNever));
  EXPECT_FALSE(store.rehashing());
}

}  // namespace
