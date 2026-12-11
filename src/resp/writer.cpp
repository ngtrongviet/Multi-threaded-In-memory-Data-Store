// RESP2 reply encoder. Every function reserves the bytes it needs with one prepare() call and
// writes straight into them: no temporary strings, no streams, no allocation of its own.
#include "resp/writer.h"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <system_error>

#include "util/buffer.h"

namespace coreshard::resp {
namespace {

// The longest decimal form of a 64-bit integer has 20 characters, both for the most negative
// int64 ("-9223372036854775808") and for the largest size_t ("18446744073709551615").
constexpr std::size_t kMaxDigits = 20;

// Room for one "<prefix><digits>\r\n" line.
constexpr std::size_t kMaxHeader = 1 + kMaxDigits + 2;

// Writes "<prefix><value>\r\n" at `p`; returns one past the last byte written.
template <typename Integer>
char* put_header(char* p, char prefix, Integer value) noexcept {
  *p++ = prefix;
  const auto [end, error] = std::to_chars(p, p + kMaxDigits, value);
  assert(error == std::errc{});  // kMaxDigits always suffices
  p = end;
  *p++ = '\r';
  *p++ = '\n';
  return p;
}

template <typename Integer>
void write_header(Buffer& out, char prefix, Integer value) {
  char* const start = out.prepare(kMaxHeader).data();
  out.commit(static_cast<std::size_t>(put_header(start, prefix, value) - start));
}

}  // namespace

void write_ok(Buffer& out) { out.append("+OK\r\n"); }

void write_simple(Buffer& out, std::string_view text) {
  assert(text.find_first_of("\r\n") == std::string_view::npos);
  char* p = out.prepare(text.size() + 3).data();
  *p++ = '+';
  p = std::ranges::copy(text, p).out;
  *p++ = '\r';
  *p = '\n';
  out.commit(text.size() + 3);
}

void write_error(Buffer& out, std::string_view message) {
  char* p = out.prepare(message.size() + 3).data();
  *p++ = '-';
  char* const end = std::ranges::copy(message, p).out;
  std::replace_if(p, end, [](char c) { return c == '\r' || c == '\n'; }, ' ');
  p = end;
  *p++ = '\r';
  *p = '\n';
  out.commit(message.size() + 3);
}

void write_integer(Buffer& out, std::int64_t n) { write_header(out, ':', n); }

void write_bulk(Buffer& out, std::string_view bytes) {
  char* const start = out.prepare(kMaxHeader + bytes.size() + 2).data();
  char* p = put_header(start, '$', bytes.size());
  p = std::ranges::copy(bytes, p).out;
  *p++ = '\r';
  *p++ = '\n';
  out.commit(static_cast<std::size_t>(p - start));
}

void write_null_bulk(Buffer& out) { out.append("$-1\r\n"); }

void write_array_header(Buffer& out, std::size_t count) { write_header(out, '*', count); }

void write_null_array(Buffer& out) { out.append("*-1\r\n"); }

}  // namespace coreshard::resp
