// Strict parsing and overflow-checked addition for the 64-bit integers inside commands: INCRBY's
// increment, EXPIRE's seconds, SET's EX value, and the stored value that INCR updates.
#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace coreshard {

// Parses `text` as a signed 64-bit decimal integer, accepting only its canonical spelling: "0",
// or an optional '-' followed by digits that don't start with 0. So "+5", "007", "-0", " 5",
// "5 ", "" and anything outside [-2^63, 2^63 - 1] are all rejected.
//
// The spec asks for strict signed 64-bit parsing and leaves edge cases such as "+5" and "007" to
// M2's difftest. Accepting one spelling per number also means INCR accepts a stored value exactly
// when it is the text INCR itself would have written.
[[nodiscard]] constexpr std::optional<std::int64_t> parse_int64(std::string_view text) noexcept {
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  const bool negative = !text.empty() && text.front() == '-';
  const std::string_view digits = negative ? text.substr(1) : text;
  if (digits.empty() || digits.size() > 19) {  // 2^63 has 19 digits
    return std::nullopt;
  }
  if (digits.front() == '0') {  // only "0" itself may start with a zero
    return digits.size() == 1 && !negative ? std::optional<std::int64_t>(0) : std::nullopt;
  }
  // Accumulate the value as a negative number. int64 has one more negative value than positive
  // ones, so -2^63 fits on the way, and the overflow test below never overflows itself.
  std::int64_t value = 0;
  for (const char c : digits) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    const int digit = c - '0';
    // value * 10 - digit >= kMin, rearranged so that no step can overflow. Integer division
    // truncates towards zero, which for this negative quotient is exactly the ceiling we need.
    if (value < (kMin + digit) / 10) {
      return std::nullopt;
    }
    value = value * 10 - digit;
  }
  if (negative) {
    return value;
  }
  if (value == kMin) {  // 2^63 is one too many for a positive int64
    return std::nullopt;
  }
  return -value;
}

// lhs + rhs, or nullopt if the sum doesn't fit in an int64. Signed overflow is undefined
// behaviour in C++, so the test runs before the addition, never after it.
[[nodiscard]] constexpr std::optional<std::int64_t> checked_add(std::int64_t lhs,
                                                                std::int64_t rhs) noexcept {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  if ((rhs > 0 && lhs > kMax - rhs) || (rhs < 0 && lhs < kMin - rhs)) {
    return std::nullopt;
  }
  return lhs + rhs;
}

}  // namespace coreshard
