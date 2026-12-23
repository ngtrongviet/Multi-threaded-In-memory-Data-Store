// StripedStore and its Guard (spec M3 tasks 3 and 4): which stripe a key is in, the locking
// discipline, and what it buys under real threads: no lost update, an atomic MSET, no deadlock.
// The threaded tests run every suite's preset, the tsan one included, where ThreadSanitizer checks
// each access they make.
#include "store/striped_store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "cmd/table.h"
#include "util/buffer.h"
#include "util/clock.h"
#include "util/hash.h"

namespace {

using coreshard::Buffer;
using coreshard::FakeClock;
using coreshard::store::kNoExpiry;
using coreshard::store::StripedStore;
using coreshard::store::TimerReport;

// One thread's way into the shared store: its own reply buffer and clock, as each event loop has.
class Client {
 public:
  Client(const coreshard::cmd::CommandTable& table, StripedStore& store)
      : table_(&table), store_(&store) {}

  std::string run(const std::vector<std::string>& args) {
    const std::vector<std::string_view> argv(args.begin(), args.end());
    coreshard::cmd::execute(*table_, argv, *store_, clock_, out_);
    const auto bytes = out_.readable();
    std::string reply(bytes.data(), bytes.size());
    out_.clear();
    return reply;
  }

 private:
  const coreshard::cmd::CommandTable* table_;
  StripedStore* store_;
  FakeClock clock_;
  Buffer out_;
};

// `count` keys that all lie in different stripes, so a command naming them takes `count` locks.
std::vector<std::string> keys_in_distinct_stripes(const StripedStore& store, std::size_t count) {
  std::vector<std::string> keys;
  std::set<std::size_t> used;
  for (int i = 0; keys.size() < count; ++i) {
    std::string key = "key:" + std::to_string(i);
    if (used.insert(store.stripe_of(key)).second) {
      keys.push_back(std::move(key));
    }
  }
  return keys;
}

TEST(StripedStore, NeedsAtLeastOneStripe) {
  EXPECT_THROW(StripedStore(0), std::invalid_argument);
  EXPECT_EQ(StripedStore(1).stripe_count(), 1U);
  EXPECT_EQ(StripedStore(256).stripe_count(), 256U);
}

// The stripe comes from the hash's high 32 bits, leaving the low bits to the table's buckets.
TEST(StripedStore, PicksTheStripeFromTheHighHalfOfTheHash) {
  const StripedStore store(64);
  for (int i = 0; i < 1000; ++i) {
    const std::string key = "k" + std::to_string(i);
    EXPECT_EQ(store.stripe_of(key), (coreshard::hash_key(key) >> 32U) % 64U) << key;
  }
  EXPECT_EQ(store.stripe_of(""), (coreshard::hash_key("") >> 32U) % 64U);
}

TEST(StripedStore, SpreadsKeysOverEveryStripe) {
  const StripedStore store(64);
  std::vector<int> keys_per_stripe(64);
  for (int i = 0; i < 64'000; ++i) {
    ++keys_per_stripe[store.stripe_of("user:" + std::to_string(i))];
  }
  // 1,000 expected per stripe; a fair hash stays within a few percent (sigma is about 31).
  const auto [fewest, most] = std::ranges::minmax(keys_per_stripe);
  EXPECT_GT(fewest, 850);
  EXPECT_LT(most, 1150);
}

TEST(StripedStore, LockAllReachesEveryStripe) {
  StripedStore store(16);
  {
    StripedStore::Guard all = store.lock_all();
    for (int i = 0; i < 100; ++i) {
      all.insert_or_assign("k" + std::to_string(i), "v", kNoExpiry);
    }
    EXPECT_EQ(all.size(), 100U);
  }
  EXPECT_EQ(store.lock_all().size(), 100U);
  store.lock_all().clear();
  EXPECT_EQ(store.lock_all().size(), 0U);
}

// A key named twice, or two keys in one stripe, must lock that stripe once: std::mutex is not
// recursive, and locking it twice from one thread would deadlock.
TEST(StripedStore, LocksEachStripeOnceHoweverOftenItsKeysAreNamed) {
  StripedStore store(64);
  const std::vector<std::string> keys = keys_in_distinct_stripes(store, 2);
  {
    StripedStore::Guard guard(store);
    for (int i = 0; i < 3; ++i) {
      guard.add(keys[0]);
      guard.add(keys[1]);
    }
    guard.lock();
    guard.insert_or_assign(keys[0], "a", kNoExpiry);
    guard.insert_or_assign(keys[1], "b", kNoExpiry);
  }  // unlocks each stripe once; a second unlock of a std::mutex is undefined behaviour
  EXPECT_EQ(store.lock_all().size(), 2U);
}

// MSET of 40 keys in 40 stripes outgrows the guard's 16 inline slots and moves to the heap.
TEST(StripedStore, HoldsMoreStripesThanFitInline) {
  StripedStore store(64);
  const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
  Client client(table, store);
  const std::vector<std::string> keys = keys_in_distinct_stripes(store, 40);
  std::vector<std::string> mset{"MSET"};
  std::vector<std::string> mget{"MGET"};
  std::string expected = "*40\r\n";
  for (const std::string& key : keys) {
    mset.insert(mset.end(), {key, key + "!"});
    mget.push_back(key);
    expected += "$" + std::to_string(key.size() + 1) + "\r\n" + key + "!\r\n";
  }
  EXPECT_EQ(client.run(mset), "+OK\r\n");
  EXPECT_EQ(client.run(mget), expected);
}

// The safety net for a wrong key position in the command table: a handler that touches a key
// whose stripe its command didn't lock. Debug builds stop at once; release builds would race.
TEST(StripedStoreDeathTest, AssertsOnAKeyOutsideTheLockedStripes) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");  // re-executes the binary: safe under TSan
  StripedStore store(64);
  const std::vector<std::string> keys = keys_in_distinct_stripes(store, 2);
  StripedStore::Guard guard(store);
  guard.add(keys[0]);
  guard.lock();
  EXPECT_DEBUG_DEATH(static_cast<void>(guard.find(keys[1], 0)), "locked stripes");
}

// Spec M3 tests, at the unit level: no lost update when threads INCR the same counters.
TEST(StripedStoreThreads, ConcurrentIncrsLoseNothing) {
  constexpr int kThreads = 8;
  constexpr int kIncrsPerThread = 5'000;
  constexpr int kCounters = 10;
  StripedStore store(64);
  const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
  {
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&table, &store, t] {
        Client client(table, store);
        for (int i = 0; i < kIncrsPerThread; ++i) {
          const std::string reply = client.run({"INCR", "c" + std::to_string((i + t) % kCounters)});
          ASSERT_EQ(reply.front(), ':') << reply;
        }
      });
    }
  }  // joined
  Client client(table, store);
  long long total = 0;
  for (int c = 0; c < kCounters; ++c) {
    const std::string reply = client.run({"GET", "c" + std::to_string(c)});  // "$4\r\n4000\r\n"
    total += std::stoll(reply.substr(reply.find("\r\n") + 2));
  }
  EXPECT_EQ(total, static_cast<long long>(kThreads) * kIncrsPerThread);
}

// True if every element of an array reply is the same bulk string. The writers below use values
// of one fixed width, so equal elements mean equal chunks of the reply.
bool all_elements_equal(std::string_view reply, std::size_t count) {
  const std::string header = "*" + std::to_string(count) + "\r\n";
  if (!reply.starts_with(header)) {
    return false;
  }
  reply.remove_prefix(header.size());
  if (reply.size() % count != 0) {
    return false;
  }
  const std::size_t each = reply.size() / count;
  for (std::size_t i = 1; i < count; ++i) {
    if (reply.substr(i * each, each) != reply.substr(0, each)) {
      return false;
    }
  }
  return true;
}

// Spec M3 task 4: in locked mode MSET is atomic. MSET holds all of its stripes while it writes,
// and MGET holds the same stripes while it reads, so a reader sees all of a write or none of it.
TEST(StripedStoreThreads, MsetIsAtomicToMget) {
  constexpr std::size_t kKeys = 8;
  constexpr int kWrites = 3'000;
  StripedStore store(64);
  const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
  const std::vector<std::string> keys = keys_in_distinct_stripes(store, kKeys);
  Client setup(table, store);
  std::vector<std::string> first{"MSET"};
  for (const std::string& key : keys) {
    first.insert(first.end(), {key, "w0:00000"});
  }
  ASSERT_EQ(setup.run(first), "+OK\r\n");

  std::atomic<bool> writing{true};
  std::atomic<int> torn{0};
  std::atomic<int> reads{0};
  {
    std::vector<std::jthread> threads;
    for (int w = 1; w <= 2; ++w) {
      threads.emplace_back([&, w] {
        Client client(table, store);
        for (int i = 0; i < kWrites; ++i) {
          const std::string number = std::to_string(i);
          std::string value = "w";  // fixed width: "w1:00042"
          value += std::to_string(w);
          value += ':';
          value.append(5 - number.size(), '0');
          value += number;
          std::vector<std::string> mset{"MSET"};
          for (const std::string& key : keys) {
            mset.insert(mset.end(), {key, value});
          }
          client.run(mset);
        }
      });
    }
    for (int r = 0; r < 2; ++r) {
      threads.emplace_back([&] {
        Client client(table, store);
        std::vector<std::string> mget{"MGET"};
        mget.insert(mget.end(), keys.begin(), keys.end());
        while (writing.load(std::memory_order_relaxed)) {
          if (!all_elements_equal(client.run(mget), kKeys)) {
            torn.fetch_add(1, std::memory_order_relaxed);
          }
          reads.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    threads[0].join();
    threads[1].join();
    writing.store(false, std::memory_order_relaxed);
  }
  EXPECT_EQ(torn.load(), 0) << "of " << reads.load() << " MGETs saw part of an MSET";
  EXPECT_GT(reads.load(), 0);
}

// Spec M3 task 4: one lock order for every command means no deadlock. Two MSETs name the same two
// keys in opposite orders; DEL, MGET, DBSIZE and FLUSHALL run alongside, the last two holding every
// stripe. Locking in argument order would deadlock here within a few thousand rounds; ctest's
// timeout turns a hang into a failure.
TEST(StripedStoreThreads, OpposingKeyOrdersDontDeadlock) {
  constexpr int kRounds = 4'000;
  StripedStore store(64);
  const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
  std::vector<std::string> keys = keys_in_distinct_stripes(store, 2);
  std::ranges::sort(keys, {}, [&store](const std::string& key) { return store.stripe_of(key); });
  const std::string& low = keys[0];
  const std::string& high = keys[1];
  const std::vector<std::vector<std::string>> commands{
      {"MSET", low, "1", high, "1"},
      {"MSET", high, "2", low, "2"},
      {"DEL", high, low},
      {"MGET", high, low},
      {"DBSIZE"},
      {"FLUSHALL"},
  };
  {
    std::vector<std::jthread> threads;
    threads.reserve(commands.size());
    for (const std::vector<std::string>& command : commands) {
      threads.emplace_back([&table, &store, &command] {
        Client client(table, store);
        for (int i = 0; i < kRounds; ++i) {
          const std::string reply = client.run(command);
          ASSERT_NE(reply.front(), '-') << reply;
        }
      });
    }
  }
  Client client(table, store);
  const std::string size = client.run({"DBSIZE"});
  EXPECT_TRUE(size == ":0\r\n" || size == ":2\r\n") << size;  // MSET writes both keys or neither
}

// Spec M5 task 6 in locked mode: every thread runs the timers of its own share of the stripes,
// and the shares together cover every stripe once.
TEST(StripedStoreTimers, EachShareExpiresTheKeysInItsOwnStripes) {
  constexpr std::int64_t kNow = FakeClock::kStartMs;
  StripedStore store(64);
  std::size_t in_even_stripes = 0;
  {
    StripedStore::Guard all = store.lock_all();
    for (int i = 0; i < 1'000; ++i) {
      const std::string key = "k" + std::to_string(i);
      all.insert_or_assign(key, "v", kNow + 10);
      in_even_stripes += store.stripe_of(key) % 2 == 0 ? 1 : 0;
    }
  }
  // Each round has a 1 ms budget, which a slow build may run out of: run rounds until no work is
  // left, as the loop does.
  const auto run_share = [&](std::size_t index) {
    TimerReport report = store.run_timers({.index = index, .count = 2}, kNow + 11, false);
    while (report.work_left) {
      report = store.run_timers({.index = index, .count = 2}, kNow + 11, false);
    }
    return report;
  };
  const TimerReport even = run_share(0);
  EXPECT_EQ(even.next_expiry_ms, std::nullopt);  // its own stripes are empty now
  EXPECT_EQ(store.lock_all().size(), 1'000 - in_even_stripes);
  const TimerReport odd = run_share(1);
  EXPECT_EQ(odd.next_expiry_ms, std::nullopt);
  EXPECT_EQ(store.lock_all().size(), 0U);
}

TEST(StripedStoreTimers, ReportTheEarliestDeadlineInTheShare) {
  constexpr std::int64_t kNow = FakeClock::kStartMs;
  StripedStore store(8);
  {
    StripedStore::Guard all = store.lock_all();
    for (int i = 0; i < 100; ++i) {
      all.insert_or_assign("k" + std::to_string(i), "v", kNow + 1'000 + i);
    }
  }
  TimerReport report = store.run_timers({}, kNow, true);
  while (report.work_left) {  // some stripes' Dicts are growing: idle rounds finish that first
    report = store.run_timers({}, kNow, true);
  }
  EXPECT_EQ(report.next_expiry_ms, kNow + 1'000);
  EXPECT_EQ(store.lock_all().size(), 100U);
}

// Spec M5 task 3: a busy loop leaves the rehash to the operations; an idle one moves buckets for
// up to 1 ms per round until it's over.
TEST(StripedStoreTimers, IdleRoundsFinishARehash) {
  StripedStore store(1);
  {
    StripedStore::Guard all = store.lock_all();
    for (int i = 0; i < 1'025; ++i) {  // fills 1,024 buckets, then starts a rehash
      all.insert_or_assign("k" + std::to_string(i), "v", kNoExpiry);
    }
  }
  EXPECT_TRUE(store.run_timers({}, FakeClock::kStartMs, false).work_left);
  int rounds = 0;
  while (store.run_timers({}, FakeClock::kStartMs, true).work_left) {
    ASSERT_LT(++rounds, 1'000);
  }
  EXPECT_EQ(store.lock_all().size(), 1'025U);
}

}  // namespace
