// Test helper: runs commands against an empty keyspace and a FakeClock, one at a time, and
// returns each reply as the exact bytes a client would receive.
#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "cmd/table.h"
#include "store/store.h"
#include "util/buffer.h"
#include "util/clock.h"

namespace coreshard::test {

class CommandHarness {
 public:
  // run({"SET", "k", "v"}) returns "+OK\r\n".
  std::string run(std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> argv(args);
    cmd::Context ctx{.store = store_, .clock = clock_, .out = out_};
    cmd::execute(table_, argv, ctx);
    close_requested_ = ctx.close_after_reply;
    const auto bytes = out_.readable();
    std::string reply(bytes.data(), bytes.size());
    out_.clear();
    return reply;
  }

  [[nodiscard]] const cmd::CommandTable& table() const { return table_; }
  [[nodiscard]] store::Store& store() { return store_; }
  [[nodiscard]] FakeClock& clock() { return clock_; }

  // True if the last command asked for the connection to be closed (QUIT).
  [[nodiscard]] bool close_requested() const { return close_requested_; }

 private:
  cmd::CommandTable table_ = cmd::make_command_table();
  store::Store store_;
  FakeClock clock_;
  Buffer out_;
  bool close_requested_ = false;
};

}  // namespace coreshard::test
