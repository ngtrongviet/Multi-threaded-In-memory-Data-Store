#include "loadgen/reply.h"

#include <charconv>
#include <cstdint>
#include <string>

namespace coreshard::loadgen {
namespace {

constexpr int kMaxDepth = 8;
constexpr std::int64_t kMaxBulk = std::int64_t{512} * 1024 * 1024;  // Redis's limit
constexpr std::int64_t kMaxElements = std::int64_t{1} << 30;

// The line that starts at `pos` (after its type byte): the index of its \r, or npos if the \r\n
// hasn't arrived.
std::size_t line_end(std::string_view in, std::size_t pos) {
  const std::size_t cr = in.find('\r', pos);
  if (cr == std::string_view::npos || cr + 1 >= in.size()) {
    return std::string_view::npos;
  }
  if (in[cr + 1] != '\n') {
    throw ProtocolError("a \\r not followed by \\n");
  }
  return cr;
}

std::int64_t parse_length(std::string_view digits) {
  std::int64_t value = 0;
  const auto* end = digits.data() + digits.size();
  const auto [ptr, ec] = std::from_chars(digits.data(), end, value);
  if (ec != std::errc() || ptr != end || digits.empty()) {
    throw ProtocolError("a length that isn't an integer: " + std::string(digits));
  }
  return value;
}

// Scans replies within one buffer. Nested arrays recurse, one level per call, at most kMaxDepth.
class Scanner {
 public:
  explicit Scanner(std::string_view in) : in_(in) {}

  // Scans the reply at `pos`. Returns the index just past it, or npos if it is incomplete.
  std::size_t scan(std::size_t pos) {
    if (pos >= in_.size()) {
      return std::string_view::npos;
    }
    const char type = in_[pos];
    const std::size_t cr = line_end(in_, pos + 1);
    if (cr == std::string_view::npos) {
      return std::string_view::npos;
    }
    const std::size_t after_line = cr + 2;
    switch (type) {
      case '+':
      case '-':
      case ':':
        return after_line;
      case '$':
        return bulk(parse_length(in_.substr(pos + 1, cr - pos - 1)), after_line);
      case '*':
        return array(parse_length(in_.substr(pos + 1, cr - pos - 1)), after_line);
      default:
        throw ProtocolError(std::string("a reply can't start with byte ") +
                            std::to_string(static_cast<unsigned char>(type)));
    }
  }

 private:
  // A bulk string of `length` bytes whose data starts at `data`.
  std::size_t bulk(std::int64_t length, std::size_t data) const {
    if (length == -1) {
      return data;  // nil
    }
    if (length < 0 || length > kMaxBulk) {
      throw ProtocolError("a bulk string length out of range");
    }
    const std::size_t end = data + static_cast<std::size_t>(length);
    if (end + 2 > in_.size()) {
      return std::string_view::npos;
    }
    if (in_[end] != '\r' || in_[end + 1] != '\n') {
      throw ProtocolError("a bulk string without its \\r\\n");
    }
    return end + 2;
  }

  // An array of `count` elements, the first at `first`.
  std::size_t array(std::int64_t count, std::size_t first) {
    if (count == -1) {
      return first;  // nil array
    }
    if (count < 0 || count > kMaxElements) {
      throw ProtocolError("an array length out of range");
    }
    if (depth_ >= kMaxDepth) {
      throw ProtocolError("arrays nested too deep");
    }
    ++depth_;
    std::size_t next = first;
    for (std::int64_t i = 0; i < count && next != std::string_view::npos; ++i) {
      next = scan(next);
    }
    --depth_;
    return next;
  }

  std::string_view in_;
  int depth_ = 0;
};

}  // namespace

std::optional<ScannedReply> scan_reply(std::string_view in) {
  const std::size_t end = Scanner(in).scan(0);
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  return ScannedReply{.size = end, .error = in.front() == '-'};
}

}  // namespace coreshard::loadgen
