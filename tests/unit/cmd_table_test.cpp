#include <gtest/gtest.h>

#include <cstddef>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "cmd/table.h"
#include "command_harness.h"

namespace {

using coreshard::cmd::Args;
using coreshard::cmd::arity_matches;
using coreshard::cmd::CommandSpec;
using coreshard::cmd::CommandTable;
using coreshard::cmd::Context;
using coreshard::cmd::Flags;
using coreshard::cmd::for_each_key_index;
using coreshard::cmd::kAdmin;
using coreshard::cmd::kMultikey;
using coreshard::cmd::kReadonly;
using coreshard::cmd::kWrite;
using coreshard::cmd::make_command_table;
using coreshard::test::CommandHarness;

void noop(Args /*args*/, Context& /*ctx*/) {}

// The spec's Scope, connection commands and stubs included.
constexpr std::string_view kScope[] = {
    "ping", "echo", "quit",    "select", "get",      "set",     "del",    "exists", "mget",
    "mset", "incr", "decr",    "incrby", "decrby",   "append",  "strlen", "expire", "pexpire",
    "ttl",  "pttl", "persist", "dbsize", "flushall", "command", "config", "client", "info"};

TEST(CommandTable, HoldsExactlyTheCommandsInScope) {
  const CommandTable table = make_command_table();
  EXPECT_EQ(table.size(), std::size(kScope));
  for (const std::string_view name : kScope) {
    const CommandSpec* const spec = table.find(name);
    ASSERT_NE(spec, nullptr) << name;
    EXPECT_EQ(spec->name, name);
  }
}

TEST(CommandTable, FindsNamesInAnyLetterCase) {
  const CommandTable table = make_command_table();
  const CommandSpec* const get = table.find("get");
  ASSERT_NE(get, nullptr);
  EXPECT_EQ(table.find("GET"), get);
  EXPECT_EQ(table.find("gEt"), get);
  EXPECT_EQ(table.find("ge"), nullptr);
  EXPECT_EQ(table.find("gets"), nullptr);
  EXPECT_EQ(table.find(""), nullptr);
  EXPECT_EQ(table.find(std::string(70'000, 'x')), nullptr);
}

TEST(CommandTable, RejectsAnInconsistentSpec) {
  const CommandSpec good{.name = "good",
                         .arity = 2,
                         .flags = kReadonly,
                         .first_key = 1,
                         .last_key = 1,
                         .key_step = 1,
                         .handler = noop};
  CommandTable table;
  table.add(good);
  EXPECT_THROW(table.add(good), std::invalid_argument);  // the same name twice

  const auto rejected = [](CommandSpec spec) {
    spec.name = "bad";
    CommandTable fresh;
    EXPECT_THROW(fresh.add(spec), std::invalid_argument);
  };
  CommandSpec spec = good;
  spec.arity = 0;
  rejected(spec);
  spec = good;
  spec.handler = nullptr;
  rejected(spec);
  spec = good;
  spec.flags = kReadonly | kWrite;  // two kinds
  rejected(spec);
  spec = good;
  spec.flags = kMultikey;  // no kind
  rejected(spec);
  spec = good;
  spec.flags = kAdmin;  // admin commands take no keys
  rejected(spec);
  spec = good;
  spec.last_key = 2;  // GET k has no key at index 2: arity 2 means indexes 0 and 1
  rejected(spec);
  spec = good;
  spec.key_step = 0;
  rejected(spec);
  spec = good;
  spec.last_key = -1;  // several keys possible, but not kMultikey
  rejected(spec);
  spec = good;
  spec.first_key = 0;  // keyless, yet last_key and key_step are set
  rejected(spec);

  CommandSpec upper = good;
  upper.name = "Good";  // names are stored in lower case
  CommandTable fresh;
  EXPECT_THROW(fresh.add(upper), std::invalid_argument);
}

TEST(CommandTable, ArityMeansExactlyOrAtLeast) {
  const CommandSpec exactly_two{.arity = 2};
  EXPECT_FALSE(arity_matches(exactly_two, 1));
  EXPECT_TRUE(arity_matches(exactly_two, 2));
  EXPECT_FALSE(arity_matches(exactly_two, 3));
  const CommandSpec at_least_two{.arity = -2};
  EXPECT_FALSE(arity_matches(at_least_two, 1));
  EXPECT_TRUE(arity_matches(at_least_two, 2));
  EXPECT_TRUE(arity_matches(at_least_two, 1000));
}

// The key indexes of each keyed command, from a sample call. M3 locks and M4 routes by these.
TEST(CommandTable, KeyPositionsPickOutTheKeys) {
  struct Case {
    std::vector<std::string_view> call;
    std::vector<std::size_t> keys;
  };
  const std::vector<Case> cases = {
      {{"get", "k"}, {1}},
      {{"set", "k", "v", "EX", "10", "NX"}, {1}},
      {{"mget", "a", "b", "c"}, {1, 2, 3}},
      {{"mset", "a", "1", "b", "2", "c", "3"}, {1, 3, 5}},
      {{"incr", "k"}, {1}},
      {{"decr", "k"}, {1}},
      {{"incrby", "k", "5"}, {1}},
      {{"decrby", "k", "5"}, {1}},
      {{"append", "k", "v"}, {1}},
      {{"strlen", "k"}, {1}},
      {{"del", "a", "b"}, {1, 2}},
      {{"exists", "a", "b", "a"}, {1, 2, 3}},
      {{"expire", "k", "10"}, {1}},
      {{"pexpire", "k", "10"}, {1}},
      {{"ttl", "k"}, {1}},
      {{"pttl", "k"}, {1}},
      {{"persist", "k"}, {1}},
      {{"dbsize"}, {}},
      {{"flushall"}, {}},
      {{"ping", "hello"}, {}},
      {{"echo", "k"}, {}},
      {{"select", "0"}, {}},
      {{"config", "get", "save"}, {}},
  };
  const CommandTable table = make_command_table();
  for (const Case& c : cases) {
    const CommandSpec* const spec = table.find(c.call.front());
    ASSERT_NE(spec, nullptr) << c.call.front();
    ASSERT_TRUE(arity_matches(*spec, c.call.size())) << c.call.front();
    std::vector<std::size_t> keys;
    for_each_key_index(*spec, c.call.size(), [&keys](std::size_t i) { keys.push_back(i); });
    EXPECT_EQ(keys, c.keys) << c.call.front();
  }
}

TEST(CommandTable, FlagsSayWhatEachCommandTouches) {
  const CommandTable table = make_command_table();
  const auto flags_of = [&table](std::string_view name) {
    const CommandSpec* const spec = table.find(name);
    return spec == nullptr ? Flags{0} : spec->flags;
  };
  for (const std::string_view name : {"set", "incr", "decr", "incrby", "decrby", "append", "expire",
                                      "pexpire", "persist", "flushall"}) {
    EXPECT_EQ(flags_of(name), kWrite) << name;
  }
  for (const std::string_view name : {"get", "strlen", "ttl", "pttl", "dbsize"}) {
    EXPECT_EQ(flags_of(name), kReadonly) << name;
  }
  EXPECT_EQ(flags_of("mset"), kWrite | kMultikey);
  EXPECT_EQ(flags_of("del"), kWrite | kMultikey);
  EXPECT_EQ(flags_of("mget"), kReadonly | kMultikey);
  EXPECT_EQ(flags_of("exists"), kReadonly | kMultikey);
  for (const std::string_view name :
       {"ping", "echo", "quit", "select", "command", "config", "client", "info"}) {
    EXPECT_EQ(flags_of(name), kAdmin) << name;
  }
}

TEST(Execute, RunsCommandsWhateverTheirLetterCase) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SET", "k", "v"}), "+OK\r\n");
  EXPECT_EQ(h.run({"get", "k"}), "$1\r\nv\r\n");
  EXPECT_EQ(h.run({"GeT", "k"}), "$1\r\nv\r\n");
}

TEST(Execute, UnknownCommandGetsRedisError) {
  CommandHarness h;
  EXPECT_EQ(h.run({"FOO"}), "-ERR unknown command 'FOO'\r\n");
  EXPECT_EQ(h.run({"foo", "a", "b c"}),
            "-ERR unknown command 'foo', with args beginning with: 'a' 'b c' \r\n");
  // An inline command typed by hand ("GETT k") reaches the table the same way.
  EXPECT_EQ(h.run({"GETT", "k"}),
            "-ERR unknown command 'GETT', with args beginning with: 'k' \r\n");
}

TEST(Execute, UnknownCommandEchoesAtMost128BytesOfArguments) {
  CommandHarness h;
  const std::string a(100, 'a');
  const std::string b(100, 'b');
  const std::string name(200, 'n');
  // The name is cut to 128 bytes. The first argument fits whole (100 bytes, plus "'" and "' ");
  // the second is cut to the 128 - 103 = 25 bytes still free; a third would not be listed.
  const std::string expected = "-ERR unknown command '" + std::string(128, 'n') +
                               "', with args beginning with: '" + a + "' '" + std::string(25, 'b') +
                               "' \r\n";
  EXPECT_EQ(h.run({name, a, b, "c"}), expected);
}

TEST(Execute, UnknownCommandCannotForgeAReply) {
  CommandHarness h;
  // CR and LF become spaces (writer.h), so the error stays one line.
  EXPECT_EQ(h.run({"x\r\n+OK"}), "-ERR unknown command 'x  +OK'\r\n");
  EXPECT_EQ(h.run({"x", "a\r\n:1"}),
            "-ERR unknown command 'x', with args beginning with: 'a  :1' \r\n");
}

TEST(Execute, WrongArgumentCountGetsRedisError) {
  CommandHarness h;
  EXPECT_EQ(h.run({"GET"}), "-ERR wrong number of arguments for 'get' command\r\n");
  EXPECT_EQ(h.run({"get", "a", "b"}), "-ERR wrong number of arguments for 'get' command\r\n");
  EXPECT_EQ(h.run({"MGET"}), "-ERR wrong number of arguments for 'mget' command\r\n");
  EXPECT_EQ(h.run({"SET", "k"}), "-ERR wrong number of arguments for 'set' command\r\n");
  EXPECT_EQ(h.run({"DBSIZE", "x"}), "-ERR wrong number of arguments for 'dbsize' command\r\n");
  EXPECT_EQ(h.store().size(), 0U);  // nothing ran
}

}  // namespace
