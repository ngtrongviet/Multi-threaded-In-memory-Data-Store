// RESP2 request parser (see parser.h). It never copies argument bytes, rejects a frame as soon as
// a byte arrives that no valid frame could contain, and never sizes an allocation from a length
// that a client has only announced.
#include "resp/parser.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace coreshard::resp {
namespace {

// Reply texts, one per kind of violation, worded like Redis's where Redis makes the same check.
// Redis also names the byte it found where a '$' should have been.
constexpr std::string_view kBadCount = "ERR Protocol error: invalid multibulk length";
constexpr std::string_view kBadLength = "ERR Protocol error: invalid bulk length";
constexpr std::string_view kNotBulk = "ERR Protocol error: expected '$'";
constexpr std::string_view kNoCrlf = "ERR Protocol error: expected CRLF after a bulk string";
constexpr std::string_view kLineTooLong = "ERR Protocol error: too big inline request";

// The count in "*<n>" comes from the client. Reserve at most this many slots up front and let the
// vector grow as arguments really arrive, so that "*1048576\r\n" alone can't make a connection
// allocate 16 MiB.
constexpr std::size_t kMaxUpfrontArgs = 1024;

enum class Field : std::uint8_t { Ok, NeedMore, Bad };

// Reads a length that ends in CRLF, starting at in[pos]: digits only, no sign, no leading zero
// (except "0" itself), at most `max`. On Ok, stores the value and moves `pos` past the CRLF.
Field read_length(std::span<const char> in, std::size_t& pos, std::size_t max, std::size_t& value) {
  std::size_t p = pos;
  std::size_t v = 0;
  for (; p < in.size() && in[p] >= '0' && in[p] <= '9'; ++p) {
    if (p > pos && v == 0) {
      return Field::Bad;  // a leading zero, as in "007"
    }
    v = v * 10 + static_cast<std::size_t>(in[p] - '0');
    if (v > max) {
      return Field::Bad;  // already too big: no need to wait for the rest
    }
  }
  if (p == in.size()) {
    return Field::NeedMore;
  }
  if (p == pos || in[p] != '\r') {
    return Field::Bad;  // no digits at all, or something other than CR after them
  }
  if (p + 1 == in.size()) {
    return Field::NeedMore;
  }
  if (in[p + 1] != '\n') {
    return Field::Bad;
  }
  pos = p + 2;
  value = v;
  return Field::Ok;
}

// What read_bulk found. Every member has a default initializer, so a return statement can name
// only the members that matter without -Wextra warning about the others.
//
// The payload comes back as an offset and a length, not as a string_view: GCC copied a
// string_view out of this struct with one 16-byte load right after two 8-byte stores, and a CPU
// can't forward two stores into one load. That stall made every argument measurably slower.
struct Bulk {
  Field field = Field::NeedMore;
  std::size_t offset = 0;    // where the payload starts in `in`, when field is Ok
  std::size_t length = 0;    // how long the payload is, when field is Ok
  std::string_view error{};  // the reply text, when field is Bad
};

// Reads the bulk string at in[pos]: "$<length>\r\n<payload>\r\n". On Ok, moves `pos` past it.
Bulk read_bulk(std::span<const char> in, std::size_t& pos) {
  if (pos == in.size()) {
    return {.field = Field::NeedMore};
  }
  if (in[pos] != '$') {
    return {.field = Field::Bad, .error = kNotBulk};  // commands hold only bulk strings
  }
  std::size_t p = pos + 1;
  std::size_t length = 0;
  const Field f = read_length(in, p, kMaxBulkBytes, length);
  if (f == Field::NeedMore) {
    return {.field = Field::NeedMore};
  }
  if (f == Field::Bad) {
    return {.field = Field::Bad, .error = kBadLength};
  }
  // The payload, then CRLF. Check each terminator byte as soon as it has arrived.
  const std::size_t available = in.size() - p;
  if ((available > length && in[p + length] != '\r') ||
      (available > length + 1 && in[p + length + 1] != '\n')) {
    return {.field = Field::Bad, .error = kNoCrlf};
  }
  if (available < length + 2) {
    return {.field = Field::NeedMore};
  }
  pos = p + length + 2;
  return {.field = Field::Ok, .offset = p, .length = length};
}

}  // namespace

ParseStatus Parser::parse(std::span<const char> in, Command& out, std::size_t& consumed) {
  assert(in.size() >= checked_);  // after NeedMore, the partial frame must still start `in`
  out.args.clear();
  out.error = {};
  consumed = 0;
  ParseStatus status = ParseStatus::NeedMore;
  if (!in.empty()) {
    status = in.front() == '*' ? parse_array(in, out, consumed) : parse_inline(in, out, consumed);
  }
  if (status != ParseStatus::Complete) {
    out.args.clear();  // `out` holds arguments only after Complete
  }
  if (status != ParseStatus::NeedMore) {
    *this = Parser{};  // the next call starts a new frame
  }
  return status;
}

ParseStatus Parser::parse_array(std::span<const char> in, Command& out, std::size_t& consumed) {
  // A call that starts at the frame's first byte collects a view of each argument as it checks
  // it. A call that resumes a frame only checks: views collected before a NeedMore would dangle
  // if the bytes moved in between.
  const bool from_start = checked_ == 0;
  if (from_start) {
    // "*-1\r\n" is RESP's null array; like Redis, treat it as a command with no arguments. Other
    // negative counts, such as the spec's "*-5", are malformed.
    if (in.size() > 1 && in[1] == '-') {
      constexpr std::string_view kNullArray = "*-1\r\n";
      const std::size_t n = std::min(in.size(), kNullArray.size());
      if (std::string_view(in.data(), n) != kNullArray.substr(0, n)) {
        out.error = kBadCount;
        return ParseStatus::Error;
      }
      if (n < kNullArray.size()) {
        return ParseStatus::NeedMore;
      }
      consumed = kNullArray.size();
      return ParseStatus::Complete;
    }
    std::size_t pos = 1;  // just past the '*'
    if (const Field f = read_length(in, pos, kMaxArgs, remaining_); f != Field::Ok) {
      if (f == Field::Bad) {
        out.error = kBadCount;
        return ParseStatus::Error;
      }
      return ParseStatus::NeedMore;  // the header is re-read next time: it's at most 10 bytes
    }
    checked_ = pos;
    out.args.reserve(std::min(remaining_, kMaxUpfrontArgs));
  }
  for (; remaining_ > 0; --remaining_) {
    const Bulk bulk = read_bulk(in, checked_);
    if (bulk.field == Field::NeedMore) {
      return ParseStatus::NeedMore;
    }
    if (bulk.field == Field::Bad) {
      out.error = bulk.error;
      return ParseStatus::Error;
    }
    if (from_start) {
      out.args.emplace_back(in.data() + bulk.offset, bulk.length);
    }
  }
  if (!from_start) {
    // The frame arrived over several calls and is now complete and checked. Walk it once more
    // from its first byte to collect the views. One extra walk per frame keeps the total work
    // linear in the frame's size; re-walking on every call would make it quadratic.
    checked_ = 0;
    return parse_array(in, out, consumed);
  }
  consumed = checked_;
  return ParseStatus::Complete;
}

// Telnet-style input: words separated by spaces or tabs, on a line that ends in "\n" or "\r\n".
// Quotes have no special meaning here (Redis would honour them); client libraries never send
// inline commands.
ParseStatus Parser::parse_inline(std::span<const char> in, Command& out, std::size_t& consumed) {
  // A line may hold at most kMaxInlineBytes bytes before its '\n'. Search only the bytes that
  // earlier calls haven't searched.
  const std::size_t limit = std::min(in.size(), kMaxInlineBytes + 1);
  const std::size_t newline = std::string_view(in.data(), limit).find('\n', checked_);
  if (newline == std::string_view::npos) {
    if (in.size() > kMaxInlineBytes) {
      out.error = kLineTooLong;  // too long already, whether or not a '\n' would follow
      return ParseStatus::Error;
    }
    checked_ = in.size();
    return ParseStatus::NeedMore;
  }
  std::string_view line(in.data(), newline);
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  constexpr std::string_view kSpaces = " \t\r\v\f";
  for (std::size_t start = line.find_first_not_of(kSpaces); start != std::string_view::npos;) {
    const std::size_t end = line.find_first_of(kSpaces, start);
    out.args.push_back(line.substr(start, end - start));
    start = line.find_first_not_of(kSpaces, end);
  }
  consumed = newline + 1;
  return ParseStatus::Complete;
}

}  // namespace coreshard::resp
