#include "cmd/router.h"

#include <array>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "cmd/table.h"
#include "util/integer.h"

namespace coreshard::cmd {
namespace {

constexpr std::string_view kCrlf = "\r\n";
constexpr std::string_view kErrBadPart = "-ERR internal error: a shard sent a malformed reply\r\n";

// The integer of a ":<n>\r\n" reply, or nothing if `reply` isn't exactly one integer reply.
std::optional<std::int64_t> integer_reply(std::string_view reply) {
  if (reply.size() < 4 || reply.front() != ':' || !reply.ends_with(kCrlf)) {
    return std::nullopt;
  }
  return parse_int64(reply.substr(1, reply.size() - 3));
}

// Removes the next bulk string ("$3\r\nfoo\r\n" or the null "$-1\r\n") from the front of `rest`
// and returns it whole, or returns nothing if `rest` doesn't start with one. Lengths come from the
// header, never from searching for "\r\n": a value may contain those bytes.
std::optional<std::string_view> take_bulk(std::string_view& rest) {
  const std::size_t end = rest.find(kCrlf);
  if (rest.empty() || rest.front() != '$' || end == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view length_text = rest.substr(1, end - 1);
  std::size_t size = end + kCrlf.size();
  if (length_text != "-1") {
    const std::optional<std::int64_t> length = parse_int64(length_text);
    if (!length || *length < 0) {
      return std::nullopt;
    }
    const auto bytes = static_cast<std::uint64_t>(*length);
    if (bytes > rest.size() || rest.size() - bytes < size + kCrlf.size()) {
      return std::nullopt;  // shorter than its header says
    }
    size += static_cast<std::size_t>(bytes);
    if (rest.substr(size, kCrlf.size()) != kCrlf) {
      return std::nullopt;
    }
    size += kCrlf.size();
  }
  const std::string_view bulk = rest.substr(0, size);
  rest.remove_prefix(size);
  return bulk;
}

// The elements of an array reply ("*2\r\n" then the elements), or nothing if malformed.
std::optional<std::string_view> array_elements(std::string_view reply) {
  const std::size_t end = reply.find(kCrlf);
  if (reply.empty() || reply.front() != '*' || end == std::string_view::npos ||
      !parse_int64(reply.substr(1, end - 1))) {
    return std::nullopt;
  }
  return reply.substr(end + kCrlf.size());
}

void append_array_header(std::string& out, std::size_t count) {
  std::array<char, 24> digits{};
  const auto [end, ec] = std::to_chars(digits.data(), digits.data() + digits.size(), count);
  assert(ec == std::errc());
  out += '*';
  out.append(digits.data(), end);
  out += kCrlf;
}

void gather_key_order(std::span<const std::string> parts, std::span<const ShardId> units,
                      std::string& out) {
  // One cursor per shard over its part's elements, which are in its keys' argument order.
  std::vector<std::string_view> rest(parts.size());
  for (std::size_t shard = 0; shard < parts.size(); ++shard) {
    if (!parts[shard].empty()) {
      const std::optional<std::string_view> elements = array_elements(parts[shard]);
      if (!elements) {
        assert(false && "kKeyOrder part isn't an array reply");
        out += kErrBadPart;
        return;
      }
      rest[shard] = *elements;
    }
  }
  std::string reply;
  append_array_header(reply, units.size());
  for (const ShardId shard : units) {
    const std::optional<std::string_view> element = take_bulk(rest[shard]);
    if (!element) {
      assert(false && "kKeyOrder part has fewer values than keys");
      out += kErrBadPart;
      return;
    }
    reply += *element;
  }
  out += reply;
}

}  // namespace

bool splits_into_units(const CommandSpec& spec, std::size_t argc) noexcept {
  if (spec.first_key <= 0 || spec.key_step <= 0 || spec.last_key != -1) {
    return false;
  }
  const auto first = static_cast<std::size_t>(spec.first_key);
  return argc > first && (argc - first) % static_cast<std::size_t>(spec.key_step) == 0;
}

void unit_shards(const CommandSpec& spec, Args args, std::size_t shards,
                 std::vector<ShardId>& out) {
  for_each_key_index(spec, args.size(),
                     [&](std::size_t i) { out.push_back(shard_of(args[i], shards)); });
}

void gather(Gather how, std::span<const std::string> parts, std::span<const ShardId> units,
            std::string& out) {
  for (const std::string& part : parts) {
    if (!part.empty() && part.front() == '-') {
      out += part;  // an error: pass it on rather than combine
      return;
    }
  }
  switch (how) {
    case Gather::kKeyOrder:
      gather_key_order(parts, units, out);
      return;
    case Gather::kSum: {
      std::int64_t sum = 0;
      for (const std::string& part : parts) {
        if (part.empty()) {
          continue;
        }
        const std::optional<std::int64_t> n = integer_reply(part);
        if (!n) {
          assert(false && "kSum part isn't an integer reply");
          out += kErrBadPart;
          return;
        }
        sum += *n;  // each part counts keys, so the sum can't come near overflowing
      }
      out += ':';
      out += std::to_string(sum);
      out += kCrlf;
      return;
    }
    case Gather::kOk:
      for (const std::string& part : parts) {
        if (!part.empty() && part != "+OK\r\n") {
          assert(false && "kOk part isn't +OK");
          out += kErrBadPart;
          return;
        }
      }
      out += "+OK\r\n";
      return;
    case Gather::kNone:
      break;
  }
  assert(false && "gather() called for a command that is never split");
  out += kErrBadPart;
}

}  // namespace coreshard::cmd
