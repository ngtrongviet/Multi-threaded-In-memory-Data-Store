// Test helper: runs commands against an empty keyspace and a FakeClock, one at a time, and
// returns each reply as the exact bytes a client would receive. The keyspace is locked mode's
// striped store, so every command goes through the same execute() and stripe locking as in the
// server.
#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "cmd/table.h"
#include "store/striped_store.h"
#include "util/buffer.h"
#include "util/clock.h"

namespace coreshard::test {

class CommandHarness {
 public:
  // run({"SET", "k", "v"}) returns "+OK\r\n".
  std::string run(std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> argv(args);
    close_requested_ = cmd::execute(table_, argv, store_, clock_, out_);
    const auto bytes = out_.readable();
    std::string reply(bytes.data(), bytes.size());
    out_.clear();
    return reply;
  }

  [[nodiscard]] const cmd::CommandTable& table() const { return table_; }
  // The whole keyspace, locked until the end of the statement: h.store().size() == 0U. Don't keep
  // the guard while calling run(), which would wait for the stripes it holds.
  [[nodiscard]] store::StripedStore::Guard store() { return store_.lock_all(); }
  [[nodiscard]] FakeClock& clock() { return clock_; }

  // True if the last command asked for the connection to be closed (QUIT).
  [[nodiscard]] bool close_requested() const { return close_requested_; }

 private:
  cmd::CommandTable table_ = cmd::make_command_table();
  store::StripedStore store_{64};
  FakeClock clock_;
  Buffer out_;
  bool close_requested_ = false;
};

}  // namespace coreshard::test
