#include "util/ascii.h"

#include <gtest/gtest.h>

namespace {

using coreshard::equals_ignore_case;
using coreshard::to_lower_ascii;
using coreshard::to_upper_ascii;

TEST(Ascii, FoldsOnlyTheTwentySixLetters) {
  EXPECT_EQ(to_lower_ascii('A'), 'a');
  EXPECT_EQ(to_lower_ascii('Z'), 'z');
  EXPECT_EQ(to_lower_ascii('q'), 'q');
  EXPECT_EQ(to_upper_ascii('a'), 'A');
  EXPECT_EQ(to_upper_ascii('z'), 'Z');
  // The neighbours of the letter ranges, and bytes outside ASCII, stay as they are.
  for (const char c : {'@', '[', '`', '{', '0', '\0', '\x80', '\xC9', '\xFF'}) {
    EXPECT_EQ(to_lower_ascii(c), c);
    EXPECT_EQ(to_upper_ascii(c), c);
  }
}

TEST(Ascii, ComparesIgnoringCase) {
  EXPECT_TRUE(equals_ignore_case("GET", "get"));
  EXPECT_TRUE(equals_ignore_case("gEt", "GeT"));
  EXPECT_TRUE(equals_ignore_case("", ""));
  EXPECT_FALSE(equals_ignore_case("get", "gets"));
  EXPECT_FALSE(equals_ignore_case("get", "got"));
  // A shortcut that ORs 0x20 into every byte would call these pairs equal.
  EXPECT_FALSE(equals_ignore_case("@", "`"));
  EXPECT_FALSE(equals_ignore_case("[", "{"));
  EXPECT_FALSE(equals_ignore_case("\xC9", "\xE9"));  // É and é in Latin-1: not ASCII letters
}

TEST(Ascii, WorksAtCompileTime) {
  static_assert(to_lower_ascii('X') == 'x');
  static_assert(equals_ignore_case("FlushAll", "flushall"));
}

}  // namespace
