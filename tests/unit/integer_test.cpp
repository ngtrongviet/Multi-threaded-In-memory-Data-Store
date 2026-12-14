#include "util/integer.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace {

using coreshard::checked_add;
using coreshard::parse_int64;

constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();

TEST(ParseInt64, AcceptsCanonicalIntegers) {
  EXPECT_EQ(parse_int64("0"), 0);
  EXPECT_EQ(parse_int64("7"), 7);
  EXPECT_EQ(parse_int64("-7"), -7);
  EXPECT_EQ(parse_int64("1000000"), 1'000'000);
  EXPECT_EQ(parse_int64("9223372036854775807"), kMax);
  EXPECT_EQ(parse_int64("-9223372036854775808"), kMin);
}

TEST(ParseInt64, RejectsEveryOtherSpelling) {
  for (const std::string_view text : {"", "-", "+5", "007", "00", "-0", "-07", " 5", "5 ", "5\n",
                                      "\t5", "1e3", "0x10", "1.0", "1_000", "12a", "--5", "5-"}) {
    EXPECT_EQ(parse_int64(text), std::nullopt) << '"' << text << '"';
  }
}

TEST(ParseInt64, RejectsValuesOutsideInt64) {
  for (const std::string_view text :
       {"9223372036854775808", "-9223372036854775809", "10000000000000000000",
        "18446744073709551616", "99999999999999999999999"}) {
    EXPECT_EQ(parse_int64(text), std::nullopt) << text;
  }
}

TEST(ParseInt64, WorksAtCompileTime) {
  static_assert(parse_int64("-42") == -42);
  static_assert(!parse_int64("042"));
}

TEST(CheckedAdd, AddsWhenTheSumFits) {
  EXPECT_EQ(checked_add(2, 3), 5);
  EXPECT_EQ(checked_add(-2, -3), -5);
  EXPECT_EQ(checked_add(kMax, 0), kMax);
  EXPECT_EQ(checked_add(kMax - 1, 1), kMax);
  EXPECT_EQ(checked_add(kMin + 1, -1), kMin);
  EXPECT_EQ(checked_add(kMax, kMin), -1);
}

TEST(CheckedAdd, ReportsOverflowInBothDirections) {
  EXPECT_EQ(checked_add(kMax, 1), std::nullopt);
  EXPECT_EQ(checked_add(1, kMax), std::nullopt);
  EXPECT_EQ(checked_add(kMin, -1), std::nullopt);
  EXPECT_EQ(checked_add(-1, kMin), std::nullopt);
  EXPECT_EQ(checked_add(kMax, kMax), std::nullopt);
  EXPECT_EQ(checked_add(kMin, kMin), std::nullopt);
}

}  // namespace
