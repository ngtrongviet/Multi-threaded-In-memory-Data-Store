// libFuzzer target for the RESP parser (spec M1 and §7). Whatever bytes arrive, it checks that:
//   1. parsing never crashes or reads outside the input, and every complete frame makes progress;
//   2. every command that parses, written back out as RESP and parsed again, comes back identical;
//   3. an array frame is the exact encoding of its arguments, so no byte was skipped or misread;
//   4. the bytes fed one at a time parse exactly as they do all at once.
// Built by the fuzz preset only; fuzz/CMakeLists.txt shows how to run it.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "resp/parser.h"
#include "resp/writer.h"
#include "util/buffer.h"

namespace {

namespace resp = coreshard::resp;
using coreshard::Buffer;

// A broken property is a bug: name it, then abort so that libFuzzer saves the input.
void check(bool ok, const char* property) {
  if (!ok) {
    std::fprintf(stderr, "resp_parser_fuzz: %s\n", property);
    std::abort();
  }
}

// Everything a byte stream parsed into: its commands in order, then how the stream ended.
struct Outcome {
  std::vector<std::vector<std::string>> commands;
  resp::ParseStatus end = resp::ParseStatus::NeedMore;  // NeedMore: the bytes ran out
  std::string error;                                    // the reply text, if `end` is Error

  bool operator==(const Outcome&) const = default;
};

// Properties 2 and 3 for one complete frame and the arguments parsed from it.
void check_frame(std::string_view frame, const std::vector<std::string_view>& args) {
  Buffer encoded;  // what a client library would send for these arguments
  resp::write_array_header(encoded, args.size());
  for (const std::string_view arg : args) {
    resp::write_bulk(encoded, arg);
  }
  const std::string_view bytes(encoded.readable().data(), encoded.size());

  resp::Parser parser;
  resp::Command again;
  std::size_t consumed = 0;
  check(parser.parse(bytes, again, consumed) == resp::ParseStatus::Complete &&
            consumed == bytes.size() && again.args == args,
        "a command written back out didn't parse back identical");

  if (frame.front() == '*') {
    // The parser accepts one spelling per number, so an array has exactly one encoding. The null
    // array is the exception: "*-1\r\n" parses to no arguments, which encode as "*0\r\n".
    check(frame == bytes || (frame == "*-1\r\n" && args.empty()),
          "an array frame isn't the encoding of its arguments");
  } else {
    for (const std::string_view word : args) {
      check(!word.empty() && word.find_first_of(" \t\r\v\f\n") == std::string_view::npos,
            "an inline word is empty or holds whitespace");
    }
  }
}

// Parses `in` as one read: frame after frame, until the bytes run out or an error stops them.
// Property 1 is checked here.
Outcome parse_all_at_once(std::span<const char> in) {
  Outcome outcome;
  resp::Parser parser;
  resp::Command command;
  while (true) {
    std::size_t consumed = 0;
    outcome.end = parser.parse(in, command, consumed);
    if (outcome.end != resp::ParseStatus::Complete) {
      check(consumed == 0 && command.args.empty(), "an unfinished frame consumed bytes");
      if (outcome.end == resp::ParseStatus::Error) {
        check(command.error.starts_with("ERR Protocol error: "), "an error without its prefix");
        outcome.error = command.error;
      }
      return outcome;
    }
    check(consumed > 0 && consumed <= in.size(), "a complete frame consumed no bytes, or too many");
    check_frame(std::string_view(in.data(), consumed), command.args);
    outcome.commands.emplace_back(command.args.begin(), command.args.end());
    in = in.subspan(consumed);
  }
}

// Feeds `in` to one parser a byte at a time, as the slowest client would, so that the calls
// resume frames at every possible place: inside a count, a length, a payload or a CRLF.
Outcome parse_one_byte_at_a_time(std::span<const char> in) {
  Outcome outcome;
  Buffer buffer;
  resp::Parser parser;
  resp::Command command;
  for (std::size_t i = 0; i < in.size(); ++i) {
    buffer.append(std::string_view(in.data() + i, 1));
    while (true) {
      std::size_t consumed = 0;
      outcome.end = parser.parse(buffer.readable(), command, consumed);
      if (outcome.end == resp::ParseStatus::NeedMore) {
        break;
      }
      if (outcome.end == resp::ParseStatus::Error) {
        outcome.error = command.error;
        return outcome;
      }
      outcome.commands.emplace_back(command.args.begin(), command.args.end());
      buffer.consume(consumed);
    }
  }
  return outcome;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  // char may alias any object, so reading the input through a char pointer is well defined.
  const std::span<const char> in(reinterpret_cast<const char*>(data), size);
  const Outcome all_at_once = parse_all_at_once(in);
  check(parse_one_byte_at_a_time(in) == all_at_once,
        "the bytes fed one at a time parsed differently from all at once");  // property 4
  return 0;
}
