// Connection commands and client-compatibility stubs, driven through the command table.
#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "command_harness.h"

namespace {

using coreshard::test::CommandHarness;

constexpr std::string_view kNotInteger = "-ERR value is not an integer or out of range\r\n";

TEST(AdminCommands, PingRepliesPongOrItsArgument) {
  CommandHarness h;
  EXPECT_EQ(h.run({"PING"}), "+PONG\r\n");
  EXPECT_EQ(h.run({"ping", "hello world"}), "$11\r\nhello world\r\n");
  EXPECT_EQ(h.run({"PING", "a", "b"}), "-ERR wrong number of arguments for 'ping' command\r\n");
}

TEST(AdminCommands, EchoRepliesWithItsArgument) {
  CommandHarness h;
  EXPECT_EQ(h.run({"ECHO", std::string_view("a\0\r\n", 4)}), std::string("$4\r\na\0\r\n\r\n", 10));
  EXPECT_EQ(h.run({"ECHO"}), "-ERR wrong number of arguments for 'echo' command\r\n");
}

// The connection sends the +OK, then closes without running anything that followed QUIT.
TEST(AdminCommands, QuitRepliesOkThenAsksToClose) {
  CommandHarness h;
  EXPECT_EQ(h.run({"PING"}), "+PONG\r\n");
  EXPECT_FALSE(h.close_requested());
  EXPECT_EQ(h.run({"QUIT"}), "+OK\r\n");
  EXPECT_TRUE(h.close_requested());
}

TEST(AdminCommands, SelectAcceptsOnlyDatabaseZero) {
  CommandHarness h;
  EXPECT_EQ(h.run({"SELECT", "0"}), "+OK\r\n");
  EXPECT_EQ(h.run({"SELECT", "1"}), "-ERR DB index is out of range\r\n");
  EXPECT_EQ(h.run({"SELECT", "-1"}), "-ERR DB index is out of range\r\n");
  EXPECT_EQ(h.run({"SELECT", "zero"}), kNotInteger);
  EXPECT_EQ(h.run({"SELECT", "00"}), kNotInteger);
  EXPECT_EQ(h.run({"SELECT", "2147483648"}),  // beyond a C int, which is how Redis parses it
            "-ERR value is out of range, value must between -2147483648 and 2147483647\r\n");
}

TEST(AdminCommands, CommandStubRepliesWithAnEmptyArray) {
  CommandHarness h;
  EXPECT_EQ(h.run({"COMMAND"}), "*0\r\n");
  EXPECT_EQ(h.run({"COMMAND", "DOCS"}), "*0\r\n");
  EXPECT_EQ(h.run({"command", "docs", "get"}), "*0\r\n");
  EXPECT_EQ(h.run({"COMMAND", "COUNT"}), "-ERR unknown subcommand 'COUNT'. Try COMMAND HELP.\r\n");
}

TEST(AdminCommands, ConfigGetStubRepliesWithAnEmptyArray) {
  CommandHarness h;
  EXPECT_EQ(h.run({"CONFIG", "GET", "save"}), "*0\r\n");
  EXPECT_EQ(h.run({"config", "get", "save", "appendonly"}), "*0\r\n");
  EXPECT_EQ(h.run({"CONFIG", "GET"}),
            "-ERR wrong number of arguments for 'config|get' command\r\n");
  EXPECT_EQ(h.run({"CONFIG"}), "-ERR wrong number of arguments for 'config' command\r\n");
  EXPECT_EQ(h.run({"config", "set", "save", ""}),
            "-ERR unknown subcommand 'set'. Try CONFIG HELP.\r\n");
}

TEST(AdminCommands, ClientStubsReplyOk) {
  CommandHarness h;
  EXPECT_EQ(h.run({"CLIENT", "SETNAME", "worker-1"}), "+OK\r\n");
  EXPECT_EQ(h.run({"client", "setinfo", "LIB-NAME", "redis-py"}), "+OK\r\n");
  EXPECT_EQ(h.run({"CLIENT", "SETNAME"}),
            "-ERR wrong number of arguments for 'client|setname' command\r\n");
  EXPECT_EQ(h.run({"CLIENT", "SETINFO", "LIB-VER"}),
            "-ERR wrong number of arguments for 'client|setinfo' command\r\n");
  EXPECT_EQ(h.run({"CLIENT", "LIST"}), "-ERR unknown subcommand 'LIST'. Try CLIENT HELP.\r\n");
}

TEST(AdminCommands, InfoRepliesWithAServerSection) {
  CommandHarness h;
  const std::string reply = h.run({"INFO"});
  // One bulk string: "$<length>\r\n# Server\r\ncoreshard_version:<version>\r\n\r\n".
  ASSERT_TRUE(reply.starts_with('$'));
  const std::size_t header_end = reply.find("\r\n");
  ASSERT_NE(header_end, std::string::npos);
  const std::size_t length = std::stoul(reply.substr(1, header_end - 1));
  EXPECT_EQ(reply.size(), header_end + 2 + length + 2);
  const std::string_view body = "# Server\r\ncoreshard_version:";
  EXPECT_EQ(reply.substr(header_end + 2, body.size()), body);
  EXPECT_TRUE(reply.ends_with("\r\n\r\n"));
  EXPECT_EQ(h.run({"INFO", "keyspace"}), reply);  // section names are ignored
}

}  // namespace
