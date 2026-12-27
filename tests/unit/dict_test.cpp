// Dict (spec M5 tasks 1-4): the model test and the edge cases of the spec's M5 tests.
#include "store/dict.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "store/expiry.h"
#include "util/hash.h"

namespace {

using coreshard::hash_key;
using coreshard::store::Deadline;
using coreshard::store::Dict;
using coreshard::store::Entry;
using coreshard::store::kNoExpiry;

// TSan slows every memory access down: a single-threaded test gains nothing from it, so it runs
// a fifth of the operations there. ASan and every other build run the spec's 5M.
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

constexpr Deadline kNever = Deadline::max();

std::string key_of(std::size_t i) { return "k" + std::to_string(i); }

// Inserts k0, k1, ... until the table is full, then one more key, which starts a rehash. Returns
// the number of keys inserted. The new array is twice the old: `buckets` of them before.
std::size_t fill_until_rehash(Dict& dict, std::size_t buckets) {
  std::size_t i = 0;
  while (dict.bucket_count(0) < buckets || !dict.rehashing()) {
    dict.insert_or_assign(key_of(i), "v" + std::to_string(i));
    ++i;
  }
  return i;
}

// The ht[0] bucket of `key`, during a rehash.
std::size_t old_bucket(const Dict& dict, std::string_view key) {
  return static_cast<std::size_t>(hash_key(key) & (dict.bucket_count(0) - 1));
}

struct ModelEntry {
  std::string value;
  std::int64_t expire_at_ms = kNoExpiry;
  std::uint64_t ttl_version = 0;
};
using Model = std::unordered_map<std::string, ModelEntry>;

void expect_same_entry(const Entry* entry, const Model& model, const std::string& key) {
  const auto it = model.find(key);
  if (it == model.end()) {
    ASSERT_EQ(entry, nullptr) << key;
    return;
  }
  ASSERT_NE(entry, nullptr) << key;
  ASSERT_EQ(entry->key(), key);
  ASSERT_EQ(entry->value(), it->second.value) << key;
  ASSERT_EQ(entry->expire_at_ms(), it->second.expire_at_ms) << key;
  ASSERT_EQ(entry->ttl_version(), it->second.ttl_version) << key;
}

// Spec M5 tests: 5M random operations (insert, find, erase, TTL update) on Dict and on a
// std::unordered_map model, compared after every operation; and a rehash under way for at least
// 20% of them, so that mid-rehash states are covered. Each operation's result and the size are
// compared every time, 1,000 random keys every 100,000 operations, and every key at the end.
// (Checking every key more often would distort the test: each find() moves a bucket, so a full
// check finishes whatever rehash is under way.)
TEST(DictModel, MatchesAnUnorderedMapOverMillionsOfRandomOperations) {
  constexpr std::size_t kOperations = kUnderTsan ? 1'000'000 : 5'000'000;
  constexpr std::size_t kSpotCheckEvery = 100'000;
  Dict dict;
  Model model;
  std::uint64_t versions = 0;  // the model's copy of Dict's version counter
  std::mt19937_64 random(20'260'102);
  std::size_t rehashing = 0;

  const auto spot_check = [&](std::size_t range) {
    for (std::size_t i = 0; i < 1'000; ++i) {
      const std::string key = key_of(random() % range);
      expect_same_entry(dict.find(key), model, key);
    }
  };
  const auto full_check = [&] {
    ASSERT_EQ(dict.size(), model.size());
    for (const auto& [key, expected] : model) {
      expect_same_entry(dict.find(key), model, key);
    }
  };

  for (std::size_t op = 0; op < kOperations; ++op) {
    // Keys come from a range that grows with the operation count, so the table keeps growing:
    // most inserts add a key, and the table is often in the middle of a rehash.
    const std::size_t range = 64 + op;
    const std::string key = key_of(random() % range);
    const std::uint64_t dice = random() % 100;
    if (dice < 45) {  // insert or assign
      // Mostly short values; some long enough to live on the heap rather than in the string.
      std::string value = std::to_string(random());
      if (random() % 8 == 0) {
        value.append(40, 'x');
      }
      const auto [entry, inserted] = dict.insert_or_assign(key, value);
      const bool new_key = !model.contains(key);
      ASSERT_EQ(inserted, new_key) << "op " << op;
      model[key].value = std::move(value);
      expect_same_entry(entry, model, key);
    } else if (dice < 65) {  // find
      expect_same_entry(dict.find(key), model, key);
    } else if (dice < 75) {  // erase: by key, or the entry find() returned
      const bool existed = model.erase(key) == 1;
      if (dice < 70) {
        ASSERT_EQ(dict.erase(key), existed) << "op " << op;
      } else if (Entry* const entry = dict.find(key); entry != nullptr) {
        ASSERT_TRUE(existed) << "op " << op;
        dict.erase(*entry);
      } else {
        ASSERT_FALSE(existed) << "op " << op;
      }
    } else {  // TTL update on a key that exists, or none
      Entry* const entry = dict.find(key);
      const auto it = model.find(key);
      ASSERT_EQ(entry != nullptr, it != model.end()) << "op " << op;
      if (entry != nullptr) {
        const std::int64_t expire_at_ms =
            random() % 4 == 0 ? kNoExpiry : static_cast<std::int64_t>(random() % 1'000'000);
        dict.set_ttl(*entry, expire_at_ms);
        it->second.expire_at_ms = expire_at_ms;
        it->second.ttl_version = ++versions;
        expect_same_entry(entry, model, key);
      }
    }
    ASSERT_EQ(dict.size(), model.size()) << "op " << op;
    if (dict.rehashing()) {
      ++rehashing;
    }
    if ((op + 1) % kSpotCheckEvery == 0) {
      spot_check(range);
    }
  }
  full_check();
  RecordProperty("operations_mid_rehash", std::to_string(rehashing));  // in --gtest_output=xml
  EXPECT_GE(rehashing * 5, kOperations)
      << "a rehash was under way for only " << rehashing << " of " << kOperations << " ops";
}

// M7's --prefetch hints read what a lookup reads and change nothing, a rehash under way included.
TEST(Dict, PrefetchHintsChangeNothingEvenMidRehash) {
  Dict dict;
  dict.prefetch_bucket(hash_key("k0"));  // no buckets yet: nothing to ask for
  dict.prefetch_entry(hash_key("k0"));
  const std::size_t keys = fill_until_rehash(dict, 8);
  ASSERT_TRUE(dict.rehashing());
  const std::size_t index = dict.rehash_index();
  for (std::size_t i = 0; i < keys + 8; ++i) {  // present keys, and absent ones
    dict.prefetch_bucket(hash_key(key_of(i)));
    dict.prefetch_entry(hash_key(key_of(i)));
  }
  EXPECT_TRUE(dict.rehashing());
  EXPECT_EQ(dict.rehash_index(), index) << "a hint moves no bucket, unlike find()";
  EXPECT_EQ(dict.size(), keys);
  for (std::size_t i = 0; i < keys; ++i) {
    EXPECT_NE(dict.find(key_of(i)), nullptr) << i;
  }
}

TEST(Dict, StartsEmptyWithoutBuckets) {
  Dict dict;
  EXPECT_EQ(dict.size(), 0U);
  EXPECT_EQ(dict.bucket_count(0), 0U);  // nothing allocated until the first insert
  EXPECT_EQ(dict.find("k"), nullptr);
  EXPECT_FALSE(dict.erase("k"));
  EXPECT_FALSE(dict.rehashing());
}

// Spec M5 task 2: at load factor 1, a second array twice the size; every operation then moves
// one bucket, and when ht[0] is empty it is freed and the tables swap.
TEST(Dict, GrowsByDoublingAtLoadFactorOne) {
  Dict dict;
  for (std::size_t i = 0; i < 4; ++i) {
    dict.insert_or_assign(key_of(i), "v");
  }
  EXPECT_EQ(dict.bucket_count(0), 4U);
  EXPECT_FALSE(dict.rehashing());
  dict.insert_or_assign(key_of(4), "v");  // 4 keys in 4 buckets: this one starts the rehash
  ASSERT_TRUE(dict.rehashing());
  EXPECT_EQ(dict.bucket_count(1), 8U);
  EXPECT_EQ(dict.rehash_index(), 0U);
  for (std::size_t steps = 0; steps < 4 && dict.rehashing(); ++steps) {
    static_cast<void>(dict.find("anything"));  // each operation moves one bucket
  }
  EXPECT_FALSE(dict.rehashing());
  EXPECT_EQ(dict.bucket_count(0), 8U);
  EXPECT_EQ(dict.bucket_count(1), 0U);
  for (std::size_t i = 0; i < 5; ++i) {
    EXPECT_NE(dict.find(key_of(i)), nullptr) << i;
  }
}

TEST(Dict, NewKeysGoToTheNewArrayDuringARehash) {
  Dict dict;
  const std::size_t inserted = fill_until_rehash(dict, 64);
  ASSERT_TRUE(dict.rehashing());
  // The key that started the rehash went to ht[1]; so does every new key until the rehash ends.
  const std::size_t before = dict.size();
  dict.insert_or_assign("new", "v");
  EXPECT_EQ(dict.size(), before + 1);
  dict.rehash_until(kNever);
  for (std::size_t i = 0; i < inserted; ++i) {
    ASSERT_NE(dict.find(key_of(i)), nullptr) << i;
  }
  EXPECT_NE(dict.find("new"), nullptr);
}

// Spec M5 tests, edge case: erase the bucket currently being migrated.
TEST(Dict, ErasingTheBucketBeingMovedKeepsEveryOtherKey) {
  Dict dict;
  const std::size_t inserted = fill_until_rehash(dict, 1024);
  // A bucket of ht[0] with at least two keys, a few buckets ahead of the one moving next.
  std::size_t bucket = dict.rehash_index() + 2;
  std::vector<std::string> doomed;
  for (; doomed.size() < 2; ++bucket) {
    doomed.clear();
    for (std::size_t i = 0; i < inserted; ++i) {
      if (old_bucket(dict, key_of(i)) == bucket) {
        doomed.push_back(key_of(i));
      }
    }
  }
  --bucket;
  Entry* const first = dict.find(doomed[0]);  // moves one bucket before this one
  ASSERT_NE(first, nullptr);
  while (dict.rehash_index() < bucket) {
    dict.rehash_step();
  }
  ASSERT_TRUE(dict.rehashing());
  ASSERT_EQ(dict.rehash_index(), bucket);  // the doomed bucket moves next, and is still in ht[0]
  // An erase by entry moves nothing: it unlinks the key from the ht[0] bucket about to move. An
  // erase by key moves that bucket first, the remaining keys with it, then unlinks one in ht[1].
  dict.erase(*first);
  for (std::size_t i = 1; i < doomed.size(); ++i) {
    EXPECT_TRUE(dict.erase(doomed[i])) << doomed[i];
  }
  EXPECT_GT(dict.rehash_index(), bucket);
  EXPECT_EQ(dict.size(), inserted - doomed.size());
  const auto check = [&] {
    for (std::size_t i = 0; i < inserted; ++i) {
      const std::string key = key_of(i);
      const bool erased = std::find(doomed.begin(), doomed.end(), key) != doomed.end();
      const Entry* const entry = dict.find(key);
      ASSERT_EQ(entry == nullptr, erased) << key;
      if (!erased) {
        ASSERT_EQ(entry->value(), "v" + std::to_string(i));
      }
    }
  };
  check();
  dict.rehash_until(kNever);
  EXPECT_FALSE(dict.rehashing());
  check();
}

// Spec M5 tests, edge case: update a key that is still in ht[0] during a rehash. It must change
// where it is, not gain a second copy in ht[1].
TEST(Dict, UpdatingAKeyStillInTheOldArrayChangesItInPlace) {
  Dict dict;
  const std::size_t inserted = fill_until_rehash(dict, 1024);
  std::string key;
  for (std::size_t i = 0; key.empty(); ++i) {
    if (old_bucket(dict, key_of(i)) > dict.rehash_index() + 8) {
      key = key_of(i);  // a few operations won't move its bucket
    }
  }
  Entry* const before = dict.find(key);
  ASSERT_NE(before, nullptr);
  const auto [entry, inserted_again] = dict.insert_or_assign(key, "updated");
  EXPECT_FALSE(inserted_again);
  EXPECT_EQ(entry, before);  // the same entry, not a new one
  dict.set_ttl(*entry, 12'345);
  EXPECT_EQ(dict.size(), inserted);
  dict.rehash_until(kNever);
  ASSERT_FALSE(dict.rehashing());
  EXPECT_EQ(dict.size(), inserted);
  const Entry* const after = dict.find(key);
  EXPECT_EQ(after, before);  // moved to ht[1] by relinking, never copied
  EXPECT_EQ(after->value(), "updated");
  EXPECT_EQ(after->expire_at_ms(), 12'345);
}

// Spec M5 tests, edge case: clear() mid-rehash. (ASan's leak check covers the freeing.)
TEST(Dict, ClearInTheMiddleOfARehashLeavesAnEmptyWorkingTable) {
  Dict dict;
  fill_until_rehash(dict, 256);
  dict.rehash_step();
  dict.rehash_step();
  ASSERT_TRUE(dict.rehashing());
  dict.clear();
  EXPECT_EQ(dict.size(), 0U);
  EXPECT_FALSE(dict.rehashing());
  EXPECT_EQ(dict.bucket_count(0), 0U);
  EXPECT_EQ(dict.bucket_count(1), 0U);
  EXPECT_EQ(dict.find(key_of(0)), nullptr);
  const std::size_t inserted = fill_until_rehash(dict, 16);  // and it grows again as usual
  EXPECT_EQ(dict.size(), inserted);
}

// Spec M5 tests, edge case: empty and 64 MiB keys and values.
TEST(Dict, EmptyAndSixtyFourMebibyteKeysAndValues) {
  constexpr std::size_t kBig = std::size_t{64} << 20;
  Dict dict;
  dict.insert_or_assign("", "");
  const std::string big_key(kBig, 'k');
  dict.insert_or_assign(big_key, std::string(kBig, 'v'));
  dict.insert_or_assign("small", std::string(kBig, 'w'));
  ASSERT_NE(dict.find(""), nullptr);
  EXPECT_TRUE(dict.find("")->value().empty());
  const Entry* const big = dict.find(big_key);
  ASSERT_NE(big, nullptr);
  EXPECT_EQ(big->key().size(), kBig);
  EXPECT_EQ(big->value().size(), kBig);
  EXPECT_EQ(dict.find(std::string_view(big_key).substr(1)), nullptr);  // one byte shorter
  EXPECT_EQ(dict.find("small")->value().size(), kBig);
  EXPECT_TRUE(dict.erase(big_key));
  EXPECT_TRUE(dict.erase(""));
  EXPECT_EQ(dict.size(), 1U);
}

TEST(Dict, EntriesStayPutWhileTheTableGrows) {
  Dict dict;
  const auto [entry, inserted] = dict.insert_or_assign("first", "v");
  ASSERT_TRUE(inserted);
  for (std::size_t i = 0; i < 100'000; ++i) {  // about 15 doublings
    dict.insert_or_assign(key_of(i), "v");
  }
  dict.rehash_until(kNever);
  EXPECT_EQ(dict.find("first"), entry);
  EXPECT_EQ(entry->key(), "first");
}

TEST(Dict, RehashUntilStopsAtItsDeadlineAndFinishesWithTime) {
  Dict dict;
  fill_until_rehash(dict, std::size_t{1} << 16);
  ASSERT_TRUE(dict.rehashing());
  // A deadline already past: one batch of buckets, then it stops.
  EXPECT_TRUE(dict.rehash_until(std::chrono::steady_clock::now()));
  EXPECT_LE(dict.rehash_index(), 129U);
  EXPECT_FALSE(dict.rehash_until(kNever));
  EXPECT_EQ(dict.bucket_count(0), std::size_t{1} << 17);
}

TEST(Dict, EveryTtlChangeGetsAVersionNoEntryHadBefore) {
  Dict dict;
  Entry* const a = dict.insert_or_assign("a", "v").first;
  Entry* const b = dict.insert_or_assign("b", "v").first;
  EXPECT_EQ(a->ttl_version(), 0U);
  dict.set_ttl(*a, 100);
  dict.set_ttl(*b, 100);
  dict.set_ttl(*a, kNoExpiry);
  EXPECT_EQ(a->ttl_version(), 3U);
  EXPECT_EQ(b->ttl_version(), 2U);
  EXPECT_EQ(a->expire_at_ms(), kNoExpiry);
  // Deleted and set again, the key starts without a TTL, and its next version is new too: a heap
  // item from its old life can't match it.
  ASSERT_TRUE(dict.erase("b"));
  Entry* const again = dict.insert_or_assign("b", "v").first;
  EXPECT_EQ(again->expire_at_ms(), kNoExpiry);
  dict.set_ttl(*again, 100);
  EXPECT_EQ(again->ttl_version(), 4U);
}

TEST(Dict, MovesWithItsEntriesMidRehash) {
  Dict dict;
  const std::size_t inserted = fill_until_rehash(dict, 64);
  Entry* const entry = dict.find(key_of(3));
  Dict moved(std::move(dict));
  EXPECT_EQ(moved.size(), inserted);
  EXPECT_TRUE(moved.rehashing());
  EXPECT_EQ(moved.find(key_of(3)), entry);
  EXPECT_EQ(dict.size(), 0U);  // NOLINT(bugprone-use-after-move): a moved-from Dict is empty
  EXPECT_FALSE(dict.rehashing());
  dict = std::move(moved);
  EXPECT_EQ(dict.size(), inserted);
  EXPECT_EQ(dict.find(key_of(3)), entry);
}

}  // namespace
