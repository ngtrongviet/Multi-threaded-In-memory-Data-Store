// EventLoop over real TCP on 127.0.0.1, in one thread: the test acts as the clients and calls
// run_once() between their steps, so every interleaving is deterministic. The last tests run the
// loop on a thread of its own and stop it from outside, as the server does (spec M3).
#include "server/loop.h"

#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "cmd/table.h"
#include "server/dispatch.h"
#include "store/striped_store.h"
#include "util/fd.h"

namespace {

using coreshard::UniqueFd;
using coreshard::server::EventLoop;
using coreshard::server::listen_reuseport;
using coreshard::server::local_port;

// A blocking TCP client. connect() succeeds as soon as the kernel has queued the connection in
// the listen backlog, before the loop accepts it.
UniqueFd connect_to(std::uint16_t port) {
  UniqueFd client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
    ADD_FAILURE() << "connect: " << std::generic_category().message(errno);
  }
  return client;
}

void send_all(const UniqueFd& client, std::string_view bytes) {
  while (!bytes.empty()) {
    const ssize_t n = ::send(client.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL);
    ASSERT_GT(n, 0);
    bytes.remove_prefix(static_cast<std::size_t>(n));
  }
}

// Runs the loop until `done()` holds, for at most about two seconds.
template <typename Done>
bool run_until(EventLoop& loop, Done done) {
  for (int round = 0; round < 200; ++round) {
    if (done()) {
      return true;
    }
    loop.run_once(10);
  }
  return done();
}

// Sends `request`, then runs the loop until `reply_size` bytes have come back.
std::string exchange(EventLoop& loop, const UniqueFd& client, std::string_view request,
                     std::size_t reply_size) {
  send_all(client, request);
  std::string reply;
  run_until(loop, [&] {
    std::array<char, 4096> chunk;
    while (true) {
      const ssize_t n = ::recv(client.get(), chunk.data(), chunk.size(), MSG_DONTWAIT);
      if (n <= 0) {
        break;
      }
      reply.append(chunk.data(), static_cast<std::size_t>(n));
    }
    return reply.size() >= reply_size;
  });
  return reply;
}

// Receives exactly `size` bytes, blocking: for clients of a loop that runs on another thread.
std::string receive_exactly(const UniqueFd& client, std::size_t size) {
  std::string bytes(size, '\0');
  std::size_t got = 0;
  while (got < size) {
    const ssize_t n = ::recv(client.get(), bytes.data() + got, size - got, 0);
    if (n <= 0) {
      ADD_FAILURE() << "the server closed the connection or failed after " << got << " bytes";
      break;
    }
    got += static_cast<std::size_t>(n);
  }
  bytes.resize(got);
  return bytes;
}

class EventLoopTest : public ::testing::Test {
 protected:
  // A listening socket on a free port, as the server gives each loop.
  static UniqueFd listener() {
    return std::move(listen_reuseport({.port = 0, .count = 1}).front());
  }

  coreshard::cmd::CommandTable table_ = coreshard::cmd::make_command_table();
  coreshard::store::StripedStore store_{64};
  coreshard::server::LockedDispatcher dispatcher_{table_, store_, {}};
};

TEST_F(EventLoopTest, ServesATcpClient) {
  EventLoop loop(dispatcher_, listener());
  EXPECT_NE(loop.port(), 0);
  const UniqueFd client = connect_to(loop.port());
  EXPECT_EQ(exchange(loop, client, "PING\r\n", 7), "+PONG\r\n");
  EXPECT_EQ(exchange(loop, client, "SET k v\r\nGET k\r\n", 12), "+OK\r\n$1\r\nv\r\n");
  EXPECT_EQ(loop.connection_count(), 1U);
}

TEST_F(EventLoopTest, KeepsClientsApart) {
  EventLoop loop(dispatcher_, listener());
  std::vector<UniqueFd> clients;
  clients.reserve(20);
  for (int i = 0; i < 20; ++i) {
    clients.push_back(connect_to(loop.port()));
  }
  for (std::size_t i = 0; i < clients.size(); ++i) {
    const std::string expected = ':' + std::to_string(i + 1) + "\r\n";
    EXPECT_EQ(exchange(loop, clients[i], "INCR n\r\n", expected.size()), expected);
  }
  EXPECT_EQ(loop.connection_count(), 20U);
}

TEST_F(EventLoopTest, ClosesTheConnectionWhenTheClientCloses) {
  EventLoop loop(dispatcher_, listener());
  UniqueFd client = connect_to(loop.port());
  EXPECT_EQ(exchange(loop, client, "PING\r\n", 7), "+PONG\r\n");
  client.reset();
  EXPECT_TRUE(run_until(loop, [&] { return loop.connection_count() == 0; }));
}

TEST_F(EventLoopTest, QuitEndsTheConnection) {
  EventLoop loop(dispatcher_, listener());
  const UniqueFd client = connect_to(loop.port());
  EXPECT_EQ(exchange(loop, client, "QUIT\r\n", 5), "+OK\r\n");
  EXPECT_TRUE(run_until(loop, [&] { return loop.connection_count() == 0; }));
  std::array<char, 1> byte{};
  EXPECT_EQ(::recv(client.get(), byte.data(), byte.size(), 0), 0);  // end of stream
}

// Spec integration case, at the unit level: a client that disconnects mid-pipeline leaves the
// server serving everyone else.
TEST_F(EventLoopTest, SurvivesAClientThatLeavesMidPipeline) {
  EventLoop loop(dispatcher_, listener());
  UniqueFd leaver = connect_to(loop.port());
  std::string pipeline;
  for (int i = 0; i < 1000; ++i) {
    pipeline += "INCR n\r\n";
  }
  send_all(leaver, pipeline);
  leaver.reset();  // gone before reading a single reply
  EXPECT_TRUE(run_until(loop, [&] { return loop.connection_count() == 0; }));
  const UniqueFd other = connect_to(loop.port());
  EXPECT_EQ(exchange(loop, other, "PING\r\n", 7), "+PONG\r\n");
}

// Spec M3 task 1: every loop gets its own listening socket on one shared port.
TEST(ListenReuseport, OpensSocketsThatShareOnePort) {
  const std::vector<UniqueFd> sockets = listen_reuseport({.port = 0, .count = 4});
  ASSERT_EQ(sockets.size(), 4U);
  const std::uint16_t port = local_port(sockets.front());
  EXPECT_NE(port, 0);
  for (const UniqueFd& socket : sockets) {
    EXPECT_EQ(local_port(socket), port);
  }
}

// SO_REUSEPORT would let a second server of the same user join a port silently and take a share
// of its clients. The probe bind without it keeps M1's "Address already in use" for both kinds of
// holder: another coreshard (SO_REUSEPORT) and any other program (a plain socket).
TEST(ListenReuseport, ReportsAPortThatIsTaken) {
  const std::vector<UniqueFd> coreshard_holder = listen_reuseport({.port = 0, .count = 1});
  UniqueFd plain_holder(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(plain_holder.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address),
            0);
  ASSERT_EQ(::listen(plain_holder.get(), 1), 0);

  for (const std::uint16_t port :
       {local_port(coreshard_holder.front()), local_port(plain_holder)}) {
    try {
      const std::vector<UniqueFd> second = listen_reuseport({.port = port, .count = 2});
      ADD_FAILURE() << "listened on port " << port << ", which was taken";
    } catch (const std::system_error& e) {
      EXPECT_EQ(e.code(), std::errc::address_in_use) << port;
      EXPECT_NE(std::string(e.what()).find("bind 127.0.0.1:"), std::string::npos) << e.what();
    }
  }
}

// Restores RLIMIT_NOFILE when the test ends, however it ends.
class FileLimitGuard {
 public:
  FileLimitGuard() { EXPECT_EQ(::getrlimit(RLIMIT_NOFILE, &original_), 0); }
  ~FileLimitGuard() { ::setrlimit(RLIMIT_NOFILE, &original_); }
  FileLimitGuard(const FileLimitGuard&) = delete;
  FileLimitGuard& operator=(const FileLimitGuard&) = delete;
  FileLimitGuard(FileLimitGuard&&) = delete;
  FileLimitGuard& operator=(FileLimitGuard&&) = delete;

  // Lets the process open exactly one more descriptor.
  void allow_one_more() const {
    const int lowest_free = ::dup(STDIN_FILENO);
    ASSERT_GE(lowest_free, 0);
    ::close(lowest_free);
    rlimit lowered = original_;
    lowered.rlim_cur = static_cast<rlim_t>(lowest_free) + 1;
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &lowered), 0);
  }

 private:
  rlimit original_{};
};

// Out of descriptors, accept4() fails with EMFILE while the client waits in the backlog. With
// level-triggered epoll the loop must stop watching the listener, or it would wake up for it in a
// busy loop; once a connection closes, it accepts again.
//
// The asan preset's UBSan vptr check remembers each pair of static type and object type it has
// verified. To verify a new pair it first writes the object's vtable to a pipe (an unreadable
// address then gives EFAULT, not a crash); at the file limit pipe() fails, and UBSan reports a bad
// object. So the limited block may only run code that already ran with descriptors to spare: the
// warm-up client takes the loop once through accepting, serving and closing, and every iteration
// ends with the timers. Under Clang, LockedDispatcher::run_timers was the first code to check
// LockedDispatcher as itself; GCC already did when the fixture constructed it.
TEST_F(EventLoopTest, PausesAcceptingWhileOutOfFileDescriptors) {
  EventLoop loop(dispatcher_, listener());
  {
    UniqueFd warm_up = connect_to(loop.port());
    ASSERT_EQ(exchange(loop, warm_up, "PING\r\n", 7), "+PONG\r\n");
    warm_up.reset();
    ASSERT_TRUE(run_until(loop, [&] { return loop.connection_count() == 0; }));
  }
  UniqueFd first = connect_to(loop.port());
  const UniqueFd second = connect_to(loop.port());  // both wait in the backlog
  {
    const FileLimitGuard limit;  // from here, nothing may run for the first time (see above)
    limit.allow_one_more();      // room for `first`'s server-side socket, none for `second`'s
    EXPECT_TRUE(run_until(loop, [&] { return !loop.accepting(); }));
    EXPECT_EQ(loop.connection_count(), 1U);
    first.reset();  // the loop sees the client leave, closes its socket, and resumes
    EXPECT_TRUE(run_until(loop, [&] { return loop.accepting() && loop.connection_count() == 1; }));
  }
  EXPECT_EQ(exchange(loop, second, "PING\r\n", 7), "+PONG\r\n");
}

// A dispatcher whose backlog the test controls; it runs commands as locked mode does.
class BackloggedDispatcher final : public coreshard::server::Dispatcher {
 public:
  explicit BackloggedDispatcher(coreshard::server::Dispatcher& inner) : inner_(inner) {}
  bool command(coreshard::server::Connection& conn, coreshard::cmd::Args args,
               const coreshard::Clock& clock, coreshard::Buffer& out) override {
    return inner_.command(conn, args, clock, out);
  }
  [[nodiscard]] bool backlogged() const noexcept override { return backlogged_; }
  bool backlogged_ = false;

 private:
  coreshard::server::Dispatcher& inner_;
};

// Invariant 5: while the dispatcher is backlogged, the loop stops reading every connection, so
// the kernel's buffers fill and TCP slows the clients down. Reading resumes after.
TEST_F(EventLoopTest, StopsReadingWhileTheDispatcherIsBacklogged) {
  BackloggedDispatcher dispatcher(dispatcher_);
  EventLoop loop(dispatcher, listener());
  const UniqueFd client = connect_to(loop.port());
  ASSERT_TRUE(run_until(loop, [&loop] { return loop.connection_count() == 1; }));
  dispatcher.backlogged_ = true;
  loop.run_once(0);
  EXPECT_TRUE(loop.reading_paused());
  send_all(client, "PING\r\n");
  loop.run_once(100);  // the request is there, but nobody reads it
  char byte = 0;
  EXPECT_EQ(::recv(client.get(), &byte, 1, MSG_DONTWAIT), -1) << "no reply while paused";
  dispatcher.backlogged_ = false;
  loop.run_once(0);  // resumes: EPOLLIN is back
  EXPECT_FALSE(loop.reading_paused());
  EXPECT_EQ(exchange(loop, client, "", 7), "+PONG\r\n");
}

// The server stops each loop from its main thread: request_stop() must wake a loop that is
// blocked in epoll_wait with no timeout, and run() must then return.
TEST_F(EventLoopTest, RequestStopEndsRunFromAnotherThread) {
  EventLoop loop(dispatcher_, listener());
  std::thread runner([&loop] { loop.run(); });
  const UniqueFd client = connect_to(loop.port());
  send_all(client, "PING\r\n");
  EXPECT_EQ(receive_exactly(client, 7), "+PONG\r\n");  // the loop is running and idle again
  loop.request_stop();
  runner.join();
  EXPECT_TRUE(loop.stop_requested());
}

// A std::jthread's destructor asks its thread to stop; run() turns that into request_stop(), so
// destroying the thread can't hang waiting for a loop that never ends.
TEST_F(EventLoopTest, StopsWhenItsJthreadIsDestroyed) {
  EventLoop loop(dispatcher_, listener());
  {
    const std::jthread runner([&loop](std::stop_token stop) { loop.run(std::move(stop)); });
  }  // request_stop() and join()
  EXPECT_TRUE(loop.stop_requested());
}

}  // namespace
