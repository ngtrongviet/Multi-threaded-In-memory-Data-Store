// RESP2 request parser: turns the bytes a client sent into commands, one frame at a time.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace coreshard::resp {

// Limits from the spec (M1 task 1). Redis allows 512 MB per bulk string; coreshard allows 64 MiB.
inline constexpr std::size_t kMaxArgs = std::size_t{1} << 20;          // 1,048,576 arguments
inline constexpr std::size_t kMaxBulkBytes = std::size_t{64} << 20;    // 64 MiB per bulk string
inline constexpr std::size_t kMaxInlineBytes = std::size_t{64} << 10;  // 64 KiB per inline line

enum class ParseStatus : std::uint8_t {
  Complete,  // one whole frame: `out` holds it and `consumed` is its length in bytes
  NeedMore,  // the frame isn't complete yet: nothing consumed; call again when more bytes arrive
  Error,     // the bytes break the protocol: reply with `out.error`, then close the connection
};

// One parsed frame.
struct Command {
  // Views into the bytes given to parse(), not copies: they stay valid only while those bytes
  // do, so run the command before reading more input. A frame with no arguments ("*0", "*-1" or
  // a blank inline line) is valid; the server skips it without replying, as Redis does.
  std::vector<std::string_view> args;

  // After Error: the reply text, such as "ERR Protocol error: invalid bulk length". It points to
  // static storage, so it never dangles.
  std::string_view error;
};

// Splits one connection's input into frames.
//
// Clients send each command as an array of bulk strings: "*<n>\r\n", then n times
// "$<len>\r\n<len bytes>\r\n". Anything that doesn't start with '*' is an inline command: one
// line of words separated by spaces, as typed into telnet.
//
// A frame may arrive over many reads. The parser remembers how much of it is already checked and
// carries on from there, so a frame costs the same work however finely it is split. That memory
// is the connection's parser state: each connection needs its own Parser.
class Parser {
 public:
  // Parses the first frame in `in`. After NeedMore, call again with the same bytes plus whatever
  // has arrived since: the partial frame must still start `in`, though it may have moved in
  // memory. After Complete or Error, the next call starts a new frame. Reuse one Command across
  // calls so its vector keeps its capacity: once warm, parsing allocates nothing.
  [[nodiscard]] ParseStatus parse(std::span<const char> in, Command& out, std::size_t& consumed);

 private:
  ParseStatus parse_array(std::span<const char> in, Command& out, std::size_t& consumed);
  ParseStatus parse_inline(std::span<const char> in, Command& out, std::size_t& consumed);

  std::size_t checked_ = 0;    // bytes at the start of the frame already checked
  std::size_t remaining_ = 0;  // bulk strings the array has announced but not yet delivered
};

}  // namespace coreshard::resp
