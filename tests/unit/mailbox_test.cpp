// Mailbox and Outbox (spec M4 tasks 2, 6 and 7): a ring per ordered pair of shards, an eventfd
// per shard, and the outgoing side's overflow, ordering and once-per-iteration wake-ups.
#include "msg/mailbox.h"

#include <gtest/gtest.h>
#include <poll.h>

#include <cstddef>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

#include "msg/messages.h"
#include "msg/outbox.h"

namespace {

using coreshard::msg::Mailbox;
using coreshard::msg::Message;
using coreshard::msg::Outbox;
using coreshard::msg::Response;

bool readable(int fd) {
  pollfd entry{.fd = fd, .events = POLLIN, .revents = 0};
  return ::poll(&entry, 1, 0) == 1;
}

Message response(std::string reply) {
  auto message = std::make_unique<Response>();
  message->reply = std::move(reply);
  return message;
}

// The reply text of the next message on `ring`, or "" if it's empty.
std::string pop_reply(coreshard::msg::Ring& ring) {
  Message message;
  if (!ring.try_pop(message)) {
    return "";
  }
  return std::get<std::unique_ptr<Response>>(message)->reply;
}

TEST(Mailbox, HasARingForEveryOrderedPairOfShards) {
  Mailbox mailbox(4, 8);
  EXPECT_EQ(mailbox.shards(), 4U);
  std::set<const void*> rings;
  for (std::size_t src = 0; src < 4; ++src) {
    for (std::size_t dst = 0; dst < 4; ++dst) {
      if (src != dst) {
        EXPECT_EQ(mailbox.ring(src, dst).capacity(), 8U);
        rings.insert(&mailbox.ring(src, dst));
      }
    }
  }
  EXPECT_EQ(rings.size(), 12U) << "4 x 3 distinct rings";
  EXPECT_THROW(Mailbox(0, 8), std::invalid_argument);
  EXPECT_THROW(Mailbox(2, 6), std::invalid_argument) << "the capacity must be a power of two";
  EXPECT_EQ(Mailbox(1, 8).shards(), 1U) << "one shard: no rings, but an eventfd all the same";
}

// Wake-up suppression's shard side (M7): announce, then look in every ring into the shard.
TEST(Mailbox, PrepareToSleepAnnouncesAndRefusesWhileAMessageWaits) {
  Mailbox mailbox(3, 8);
  EXPECT_FALSE(mailbox.sleeping(1)) << "shards start awake";
  EXPECT_TRUE(mailbox.prepare_to_sleep(1)) << "nothing waits for shard 1";
  EXPECT_TRUE(mailbox.sleeping(1));
  EXPECT_FALSE(mailbox.sleeping(0));
  mailbox.woke_up(1);
  EXPECT_FALSE(mailbox.sleeping(1));

  ASSERT_TRUE(mailbox.ring(2, 1).try_push(response("late")));
  EXPECT_FALSE(mailbox.inbound_empty(1));
  EXPECT_TRUE(mailbox.inbound_empty(0)) << "only shard 1's rings hold it";
  EXPECT_TRUE(mailbox.inbound_empty(2)) << "ring(2, 1) is into shard 1, not out of shard 2's";
  EXPECT_FALSE(mailbox.prepare_to_sleep(1)) << "a message arrived: don't block";
  EXPECT_TRUE(mailbox.sleeping(1)) << "announced all the same; woke_up() withdraws it";
  mailbox.woke_up(1);
  EXPECT_EQ(pop_reply(mailbox.ring(2, 1)), "late");
  EXPECT_TRUE(mailbox.prepare_to_sleep(1));
  EXPECT_TRUE(Mailbox(1, 8).prepare_to_sleep(0)) << "one shard has no rings to look in";
}

TEST(Mailbox, NotifyMakesOnlyThatShardsEventfdReadableUntilCleared) {
  Mailbox mailbox(3, 8);
  mailbox.notify(1);
  mailbox.notify(1);  // a second wake-up before the drain costs nothing extra
  EXPECT_FALSE(readable(mailbox.wake_fd(0)));
  EXPECT_TRUE(readable(mailbox.wake_fd(1)));
  EXPECT_FALSE(readable(mailbox.wake_fd(2)));
  mailbox.clear(1);
  EXPECT_FALSE(readable(mailbox.wake_fd(1)));
  mailbox.clear(1);  // clearing what is already clear is harmless
}

TEST(Outbox, SendsAtOnceButWakesOncePerFlush) {
  Mailbox mailbox(2, 8);
  Outbox outbox(0, mailbox, 10'000);
  outbox.send(1, response("a"));
  outbox.send(1, response("b"));
  EXPECT_FALSE(readable(mailbox.wake_fd(1))) << "wake-ups wait for the end of the iteration";
  outbox.flush();
  EXPECT_TRUE(readable(mailbox.wake_fd(1)));
  EXPECT_EQ(pop_reply(mailbox.ring(0, 1)), "a");
  EXPECT_EQ(pop_reply(mailbox.ring(0, 1)), "b");
  EXPECT_FALSE(outbox.waiting());
}

// Invariant 2 needs each pair's messages in order, and invariant 5 says nobody waits for a full
// ring: what doesn't fit waits in the outbox, and later messages queue behind it even when the
// ring has room again.
// Wake-up suppression's producer side (M7): publish, then write the eventfd only of a shard that
// said it is about to sleep.
TEST(Outbox, WithSuppressionWakesOnlyShardsThatSleep) {
  Mailbox mailbox(3, 8);
  Outbox outbox(0, mailbox, 10'000, /*suppress_wakeups=*/true);
  outbox.send(1, response("to an awake shard"));
  outbox.flush();
  EXPECT_FALSE(readable(mailbox.wake_fd(1))) << "awake: it looks in its rings every iteration";
  ASSERT_TRUE(mailbox.prepare_to_sleep(2));
  outbox.send(2, response("to a sleeping shard"));
  outbox.flush();
  EXPECT_TRUE(readable(mailbox.wake_fd(2)));
  mailbox.clear(2);
  outbox.flush();
  EXPECT_FALSE(readable(mailbox.wake_fd(2))) << "nothing new since the last flush";
  EXPECT_EQ(pop_reply(mailbox.ring(0, 1)), "to an awake shard");
  EXPECT_EQ(pop_reply(mailbox.ring(0, 2)), "to a sleeping shard");

  Outbox plain(1, mailbox, 10'000);  // without suppression: every destination, awake or not
  plain.send(0, response("x"));
  plain.flush();
  EXPECT_TRUE(readable(mailbox.wake_fd(0)));
}

TEST(Outbox, KeepsOrderThroughAFullRing) {
  Mailbox mailbox(2, 2);
  Outbox outbox(0, mailbox, 10'000);
  for (const char* reply : {"1", "2", "3", "4"}) {
    outbox.send(1, response(reply));
  }
  EXPECT_TRUE(outbox.waiting());
  EXPECT_EQ(outbox.waiting_messages(), 2U);
  EXPECT_EQ(pop_reply(mailbox.ring(0, 1)), "1");  // the consumer makes room for one
  outbox.send(1, response("5"));                  // must not jump the queue into that free slot
  EXPECT_EQ(outbox.waiting_messages(), 3U);
  outbox.flush();
  EXPECT_EQ(outbox.waiting_messages(), 2U);  // "3" moved onto the ring
  std::string order = "1";
  for (int round = 0; round < 3; ++round) {
    for (std::string reply = pop_reply(mailbox.ring(0, 1)); !reply.empty();
         reply = pop_reply(mailbox.ring(0, 1))) {
      order += reply;
    }
    outbox.flush();
  }
  EXPECT_EQ(order, "12345");
  EXPECT_FALSE(outbox.waiting());
}

TEST(Outbox, IsBackloggedWhileOneDestinationWaitsOnMoreThanTheLimit) {
  Mailbox mailbox(3, 2);
  Outbox outbox(0, mailbox, 3);
  for (int i = 0; i < 5; ++i) {
    outbox.send(1, response("x"));  // 2 on the ring, 3 waiting: at the limit, not over it
  }
  EXPECT_FALSE(outbox.backlogged());
  outbox.send(2, response("y"));
  outbox.send(2, response("y"));
  outbox.send(2, response("y"));  // 2 on ring 0->2, 1 waiting
  EXPECT_FALSE(outbox.backlogged()) << "the limit is per destination, not the total";
  outbox.send(1, response("x"));  // 4 waiting for shard 1
  EXPECT_TRUE(outbox.backlogged());
  while (!pop_reply(mailbox.ring(0, 1)).empty()) {
  }
  outbox.flush();
  EXPECT_FALSE(outbox.backlogged());
}

}  // namespace
