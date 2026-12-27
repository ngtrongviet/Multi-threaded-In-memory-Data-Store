// Wake-up suppression (M7's first candidate, msg/mailbox.h) under stress: producers that write a
// shard's eventfd only while it sleeps, and a shard that goes to sleep whenever its rings are
// empty. The danger is a lost wake-up: the shard asleep while a message waits for it, which this
// counts as a poll that times out with a message in the rings. The spec asks for this test to
// run under TSan as well (the tsan preset), which checks that the rings' slots stay ordered by
// their counters; whether wake-ups are lost is the handshake's own property, which this checks
// by stress in every build.
#include <gtest/gtest.h>
#include <poll.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "msg/mailbox.h"
#include "msg/messages.h"
#include "msg/outbox.h"

namespace {

using coreshard::msg::Mailbox;
using coreshard::msg::Message;
using coreshard::msg::Outbox;
using coreshard::msg::Response;

constexpr std::size_t kShard = 0;  // the consumer; shards 1..producers send to it

struct Outcome {
  std::uint64_t sent = 0;
  std::uint64_t received = 0;
  std::uint64_t out_of_order = 0;
  std::uint64_t sleeps = 0;        // polls that could block: the handshake said "may sleep"
  std::uint64_t lost_wakeups = 0;  // polls that timed out with a message waiting
};

struct Setup {
  std::size_t producers = 3;
  std::size_t rounds = 3000;    // bursts per producer
  std::size_t max_burst = 100;  // messages per burst, 1 to this many
  int poll_ms = 1000;           // how long the consumer sleeps without a wake-up
  bool announce = true;         // false: the planted bug, a consumer that sleeps unannounced
};

// Shards 1..producers each send `rounds` bursts of 1..max_burst numbered messages to shard 0 and
// wait until shard 0 has taken the whole burst, so that the next one often finds it asleep or
// going to sleep. Bursts longer than the rings (64) go through the overflow lists. Shard 0 runs
// the event loop's sn path in miniature: drain every ring, and when none held anything, announce
// that it will sleep (unless the setup says not to) and poll its eventfd.
Outcome run(const Setup& setup) {
  const auto [producers, rounds, max_burst, poll_ms, announce] = setup;
  const std::size_t shards = producers + 1;
  Mailbox mailbox(shards, 64);
  std::vector<std::atomic<std::uint64_t>> taken(shards);  // by producer
  std::atomic<std::uint64_t> sent{0};
  std::atomic<bool> stop{false};
  std::atomic<bool> give_up{false};  // a broken handshake costs a whole poll per burst
  Outcome outcome;
  {
    std::jthread consumer([&] {
      std::vector<std::uint64_t> next(shards, 0);
      for (;;) {
        // Read before the drain: once it is set, every producer has finished, so a drain that
        // then finds nothing has seen every message.
        const bool stopping = stop.load(std::memory_order_acquire);
        bool drained = false;
        for (std::size_t src = 1; src < shards; ++src) {
          Message message;
          while (mailbox.ring(src, kShard).try_pop(message)) {
            const std::uint64_t number = std::get<std::unique_ptr<Response>>(message)->to.conn_id;
            outcome.out_of_order += number == next[src] ? 0 : 1;
            next[src] = number + 1;
            ++outcome.received;
            taken[src].fetch_add(1, std::memory_order_release);
            drained = true;
          }
        }
        if (!drained && stopping) {
          break;
        }
        if (drained || (announce && !mailbox.prepare_to_sleep(kShard))) {
          continue;
        }
        ++outcome.sleeps;
        pollfd entry{.fd = mailbox.wake_fd(kShard), .events = POLLIN, .revents = 0};
        const int ready = ::poll(&entry, 1, poll_ms);
        mailbox.woke_up(kShard);
        if (ready == 1) {
          mailbox.clear(kShard);
        } else if (!mailbox.inbound_empty(kShard)) {
          if (++outcome.lost_wakeups >= 5) {
            give_up.store(true, std::memory_order_release);
          }
        }
      }
    });

    std::vector<std::jthread> senders;
    senders.reserve(producers);
    for (std::size_t self = 1; self < shards; ++self) {
      senders.emplace_back([&, self] {
        Outbox outbox(self, mailbox, /*overflow_limit=*/1'000'000, /*suppress_wakeups=*/true);
        std::minstd_rand random(static_cast<unsigned>(self));
        std::uniform_int_distribution<std::size_t> burst(1, max_burst);
        std::uniform_int_distribution<int> pause_us(0, 7);
        std::uint64_t mine = 0;
        for (std::size_t round = 0; round < rounds && !give_up.load(std::memory_order_acquire);
             ++round) {
          if (const int us = pause_us(random); us < 3) {  // vary the timing against the consumer
            std::this_thread::sleep_for(std::chrono::microseconds(us));
          }
          for (std::size_t i = burst(random); i > 0; --i) {
            auto message = std::make_unique<Response>();
            message->to.conn_id = mine++;
            outbox.send(kShard, std::move(message));
          }
          outbox.flush();
          while (taken[self].load(std::memory_order_acquire) < mine &&
                 !give_up.load(std::memory_order_acquire)) {
            if (outbox.waiting()) {
              outbox.flush();  // the rest of a burst longer than the ring
            }
            std::this_thread::yield();
          }
        }
        while (outbox.waiting()) {  // after giving up, what still waits for room
          outbox.flush();
          std::this_thread::yield();
        }
        sent.fetch_add(mine, std::memory_order_relaxed);
      });
    }
    senders.clear();  // joins them
    stop.store(true, std::memory_order_release);
    mailbox.notify(kShard);  // in case it sleeps
  }  // joins the consumer
  outcome.sent = sent.load();
  return outcome;
}

TEST(WakeSuppression, NoWakeUpIsLostUnderStress) {
  // A wake-up lost would leave the shard asleep for the whole poll: a second, against the
  // microseconds a burst takes.
  const Outcome o = run({.producers = 3, .rounds = 3000, .max_burst = 100, .poll_ms = 1000});
  RecordProperty("sent", std::to_string(o.sent));  // in --gtest_output=json
  RecordProperty("sleeps", std::to_string(o.sleeps));
  EXPECT_EQ(o.lost_wakeups, 0U);
  EXPECT_EQ(o.received, o.sent);
  EXPECT_EQ(o.out_of_order, 0U) << "each ring is FIFO";
  EXPECT_GT(o.sent, 3U * 3000U);
  // Otherwise the handshake was never tried and the test proves nothing.
  EXPECT_GT(o.sleeps, 100U) << "the shard should have gone to sleep between bursts";
}

// The planted bug: a shard that sleeps without announcing it. Producers that suppress wake-ups
// then never write its eventfd, and the test must see it: otherwise it could not see a real one.
TEST(WakeSuppression, TheTestSeesAShardThatSleepsWithoutAnnouncing) {
  const Outcome o =
      run({.producers = 2, .rounds = 200, .max_burst = 8, .poll_ms = 5, .announce = false});
  RecordProperty("lost_wakeups", std::to_string(o.lost_wakeups));
  EXPECT_GT(o.lost_wakeups, 0U);
  EXPECT_EQ(o.received, o.sent) << "the poll's timeout still lets every message through";
  EXPECT_EQ(o.out_of_order, 0U);
}

}  // namespace
