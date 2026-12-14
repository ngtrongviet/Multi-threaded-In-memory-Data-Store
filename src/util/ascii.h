// ASCII case folding for protocol words: command names and options such as NX or EX, which Redis
// matches without regard to letter case.
#pragma once

#include <algorithm>
#include <string_view>

namespace coreshard {

// 'A'..'Z' become 'a'..'z'; every other byte comes back unchanged, bytes >= 0x80 included.
// std::tolower is no substitute: its result depends on the global locale, and passing it a
// negative char (any byte >= 0x80 where char is signed, as on x86-64 Linux) is undefined behaviour.
[[nodiscard]] constexpr char to_lower_ascii(char c) noexcept {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// 'a'..'z' become 'A'..'Z'; every other byte comes back unchanged.
[[nodiscard]] constexpr char to_upper_ascii(char c) noexcept {
  return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

// True if both strings have the same length and the same bytes once A-Z are folded to a-z.
[[nodiscard]] constexpr bool equals_ignore_case(std::string_view lhs,
                                                std::string_view rhs) noexcept {
  return std::ranges::equal(lhs, rhs,
                            [](char a, char b) { return to_lower_ascii(a) == to_lower_ascii(b); });
}

}  // namespace coreshard
