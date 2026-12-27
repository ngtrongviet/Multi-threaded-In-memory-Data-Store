// What shards send each other in sn mode (spec §3 "Message types", M4 task 3). A connection's
// shard (the origin) sends a Request to the shard that owns a key; that shard runs it on its own
// Store and sends back a Response with the reply already in RESP form, so the origin only copies
// bytes into the connection's output.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace coreshard::cmd {
struct CommandSpec;
}  // namespace coreshard::cmd

namespace coreshard::msg {

// Where a reply belongs: a connection of the origin shard, one of its reply slots (they number
// the commands that wait for other shards, in request order), and the part of that command. A
// command split across shards (MGET, DEL...) has one part per shard, numbered by shard.
struct ReplyAddress {
  std::uint64_t conn_id = 0;
  std::uint32_t slot = 0;
  std::uint16_t part = 0;
};

struct Request {
  ReplyAddress to;
  // The command, checked by the origin: found by name, the right number of arguments. The table
  // outlives every shard and is never written after startup, so all threads may read it.
  const cmd::CommandSpec* command = nullptr;
  std::vector<std::string> args;  // copies: the origin's input buffer is not the executor's to read
  // With --prefetch (M7): hash_key() of a single-key command's key, so the executing shard can
  // ask for its bucket before it reads the Request's arguments; 0 otherwise. Only ever a hint.
  std::uint64_t key_hash = 0;
};

struct Response {
  ReplyAddress to;
  std::string reply;  // RESP bytes, built by the executing shard
};

// One entry of a ring. Messages travel as unique_ptrs: a slot holds one pointer, moving it costs a
// pointer copy, and a ring or overflow list destroyed with messages still inside frees them.
using Message = std::variant<std::unique_ptr<Request>, std::unique_ptr<Response>>;

}  // namespace coreshard::msg
