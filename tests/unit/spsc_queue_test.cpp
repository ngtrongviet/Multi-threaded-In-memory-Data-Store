// SpscQueue (spec M4 task 1): FIFO order, full and empty behaviour, ownership of what it holds,
// and the two-thread stress test the spec asks for.
#include "msg/spsc_queue.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {

using coreshard::msg::SpscQueue;

TEST(SpscQueue, NeedsAPowerOfTwoOfAtLeastTwo) {
  for (const std::size_t bad : {0, 1, 3, 6, 100, 4095}) {
    EXPECT_THROW(SpscQueue<int>{bad}, std::invalid_argument) << bad;
  }
  EXPECT_EQ(SpscQueue<int>{2}.capacity(), 2U);
  EXPECT_EQ(SpscQueue<int>{4096}.capacity(), 4096U);
}

TEST(SpscQueue, PopsInPushOrder) {
  SpscQueue<int> queue(8);
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(queue.try_push(int{i}));
  }
  for (int i = 0; i < 5; ++i) {
    int out = -1;
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, i);
  }
  int out = -1;
  EXPECT_FALSE(queue.try_pop(out));
  EXPECT_EQ(out, -1) << "a failed pop leaves its argument alone";
}

// try_push never waits: a full ring says no, and the caller keeps what it tried to push.
TEST(SpscQueue, AFullQueueRefusesAndLeavesTheValueWithTheCaller) {
  SpscQueue<std::unique_ptr<int>> queue(4);
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(queue.try_push(std::make_unique<int>(i)));
  }
  auto fifth = std::make_unique<int>(4);
  int* const value = fifth.get();
  EXPECT_FALSE(queue.try_push(std::move(fifth)));
  EXPECT_EQ(fifth.get(), value);  // NOLINT(bugprone-use-after-move): a failed push moves nothing

  std::unique_ptr<int> out;
  ASSERT_TRUE(queue.try_pop(out));
  EXPECT_EQ(*out, 0);
  EXPECT_TRUE(queue.try_push(std::make_unique<int>(5))) << "one pop makes room for one push";
}

TEST(SpscQueue, WrapsAroundItsSlotsManyTimes) {
  SpscQueue<std::uint64_t> queue(4);
  for (std::uint64_t i = 0; i < 1000; ++i) {
    ASSERT_TRUE(queue.try_push(std::uint64_t{i}));
    ASSERT_TRUE(queue.try_push(i + 1'000'000));
    std::uint64_t out = 0;
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, i);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, i + 1'000'000);
  }
}

// What a queue still holds when it goes is destroyed with it: sn mode can stop with messages in
// flight, and LeakSanitizer would report any that weren't freed.
TEST(SpscQueue, FreesWhatItStillHoldsWhenDestroyed) {
  auto counted = std::make_shared<int>(0);
  {
    SpscQueue<std::shared_ptr<int>> queue(8);
    for (int i = 0; i < 3; ++i) {
      ASSERT_TRUE(queue.try_push(std::shared_ptr<int>(counted)));
    }
    EXPECT_EQ(counted.use_count(), 4);
  }
  EXPECT_EQ(counted.use_count(), 1);
}

// Spec M4 tests: one thread pushes sequence numbers, the other checks they arrive in strict
// order with none lost or repeated. 100M in optimised builds; under the sanitizers (Debug), which
// slow every atomic operation down, 1M. A small ring keeps it full and empty often, so the
// cached counters are refreshed constantly.
TEST(SpscQueue, TwoThreadsPassSequenceNumbersInStrictOrder) {
#ifdef NDEBUG
  constexpr std::uint64_t kCount = 100'000'000;
#else
  constexpr std::uint64_t kCount = 1'000'000;
#endif
  SpscQueue<std::uint64_t> queue(1024);
  std::thread producer([&queue] {
    for (std::uint64_t i = 0; i < kCount; ++i) {
      while (!queue.try_push(std::uint64_t{i})) {
        std::this_thread::yield();  // full: the test may run on fewer cores than threads
      }
    }
  });
  std::uint64_t popped = 0;
  std::uint64_t out_of_order = 0;
  std::uint64_t out = 0;
  while (popped < kCount) {  // keeps popping after a mismatch, so the producer can finish
    if (!queue.try_pop(out)) {
      std::this_thread::yield();
      continue;
    }
    if (out != popped && out_of_order++ == 0) {
      ADD_FAILURE() << "got " << out << ", expected " << popped;
    }
    ++popped;
  }
  producer.join();
  EXPECT_EQ(out_of_order, 0U);
  EXPECT_FALSE(queue.try_pop(out)) << "nothing extra arrived";
}

}  // namespace
