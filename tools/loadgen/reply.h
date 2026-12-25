// Finding where each RESP2 reply ends, for the load generator. It only needs a reply's size and
// whether it is an error (spec M6 validity check: zero errors), so it scans the bytes without
// building any values, and it doesn't share code with the server's own parser under test.
#pragma once

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace coreshard::loadgen {

struct ScannedReply {
  std::size_t size = 0;  // bytes, from the type byte through the last \r\n
  bool error = false;    // the reply is an error (-ERR ...)
};

// Bytes that can't be (part of) a RESP2 reply. The connection is then beyond saving.
class ProtocolError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// The reply at the start of `in`: its size and whether it is an error, or nullopt if more bytes
// must arrive first. Handles every RESP2 type (+ - : $ *), nil bulk strings and arrays, and
// arrays nested up to 8 deep (MGET's reply is one level). Throws ProtocolError.
[[nodiscard]] std::optional<ScannedReply> scan_reply(std::string_view in);

}  // namespace coreshard::loadgen
