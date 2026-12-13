#include "util/clock.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <thread>

namespace {

using coreshard::FakeClock;
using coreshard::RealClock;

TEST(FakeClock, MovesOnlyWhenTold) {
  FakeClock clock(1000);
  EXPECT_EQ(clock.now_ms(), 1000);
  clock.advance_ms(10'000);
  EXPECT_EQ(clock.now_ms(), 11'000);
  clock.set_ms(5);
  EXPECT_EQ(clock.now_ms(), 5);
}

TEST(FakeClock, StartsAtARealisticTime) { EXPECT_EQ(FakeClock().now_ms(), FakeClock::kStartMs); }

TEST(RealClock, ReadsUnixTimeInMilliseconds) {
  // Between 1 Jan 2024 and 1 Jan 2100 in Unix milliseconds: a reading in seconds or in
  // microseconds would fall outside.
  const RealClock clock;
  EXPECT_GT(clock.now_ms(), 1'704'067'200'000);
  EXPECT_LT(clock.now_ms(), 4'102'444'800'000);
}

TEST(RealClock, KeepsItsReadingUntilUpdated) {
  // One reading per loop iteration: every command in the iteration sees the same instant.
  RealClock clock;
  const std::int64_t first = clock.now_ms();
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  EXPECT_EQ(clock.now_ms(), first);
  clock.update();
  EXPECT_NE(clock.now_ms(), first);  // not "greater": real time may be stepped back
}

}  // namespace
