// How N shards reach each other (spec M4 task 2): one SPSC ring for every ordered pair of shards,
// and one eventfd per shard that its event loop watches. A shard pushes onto ring(me, dst) and
// writes dst's eventfd; dst reads its eventfd, then drains every ring(src, dst).
//
// Wake-up suppression (M7's first candidate, --suppress-wakeups; docs/OPTIMISATIONS.md): a shard
// that is about to block in epoll_wait says so, and the others write its eventfd only then. A
// shard that is awake drains its rings on every loop iteration anyway, so it needs no wake-up.
// The danger is the moment between "nothing to do" and blocking: a message pushed then, by a
// producer that still saw the shard awake, would wait in the ring until something else woke it.
// The handshake closes that gap, Dekker-style, with seq_cst on both sides:
//
//   shard about to block (prepare_to_sleep)    producer (Outbox::flush)
//   1. sleeping = true            (seq_cst)     1. push its messages, then publish_seq_cst()
//   2. any message in its rings?  (seq_cst)     2. sleeping?                       (seq_cst)
//      yes: don't block                            yes: write the shard's eventfd
//
// All four are seq_cst operations, so they fall into one total order consistent with each
// thread's program order. If the shard's check (2) comes after the producer's publish (1), it
// sees the message and doesn't block. Otherwise the shard's store (1) comes before the producer's
// check (2), which then sees "sleeping" and wakes it. Either way no message is left behind.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>

#include "msg/messages.h"
#include "msg/spsc_queue.h"
#include "util/fd.h"

namespace coreshard::msg {

using Ring = SpscQueue<Message>;

class Mailbox {
 public:
  // Opens shards × (shards − 1) rings of `capacity` messages each (a power of two). Throws
  // std::invalid_argument for 0 shards or a bad capacity, std::system_error if an eventfd fails.
  Mailbox(std::size_t shards, std::size_t capacity);

  // Shared by every shard thread by address; never moves.
  Mailbox(const Mailbox&) = delete;
  Mailbox& operator=(const Mailbox&) = delete;
  Mailbox(Mailbox&&) = delete;
  Mailbox& operator=(Mailbox&&) = delete;
  ~Mailbox() = default;  // frees any message still queued

  [[nodiscard]] std::size_t shards() const noexcept { return shards_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  // The ring from shard `src` to shard `dst`, src != dst. Only src's thread may push to it and
  // only dst's thread may pop from it: that is what keeps each ring single-producer,
  // single-consumer.
  [[nodiscard]] Ring& ring(std::size_t src, std::size_t dst) noexcept;

  // Shard `shard`'s eventfd, for its event loop's epoll set.
  [[nodiscard]] int wake_fd(std::size_t shard) const noexcept { return wake_[shard].get(); }

  // Makes `shard`'s eventfd readable. Any thread, after pushing to one of shard's rings.
  void notify(std::size_t shard) const noexcept;

  // Makes `shard`'s eventfd unreadable again. Only shard's own thread, and before it drains its
  // rings: a push that lands after the drain has started then still leaves the eventfd readable.
  void clear(std::size_t shard) const noexcept;

  // Wake-up suppression (above). Shard `shard`'s own thread, before it blocks: announces that it
  // is about to sleep, then returns true if it may, every ring into it being empty. False: a
  // message arrived meanwhile, so it must not block.
  [[nodiscard]] bool prepare_to_sleep(std::size_t shard) noexcept;
  // Shard `shard`'s own thread, once epoll_wait has returned: producers stop writing its eventfd.
  void woke_up(std::size_t shard) noexcept;
  // Producers, after pushing and publishing (Ring::publish_seq_cst): is `shard` blocked, or about
  // to block, so that its eventfd must be written?
  [[nodiscard]] bool sleeping(std::size_t shard) const noexcept;
  // Shard `shard`'s own thread: true if every ring into it is empty (seq_cst reads).
  [[nodiscard]] bool inbound_empty(std::size_t shard) const noexcept;

 private:
  std::size_t shards_;
  std::size_t capacity_;
  // One cache line each: written by its shard, read by every producer.
  struct alignas(kCacheLine) SleepFlag {
    std::atomic<bool> value{false};
  };

  std::vector<std::unique_ptr<Ring>> rings_;  // [src * shards_ + dst]; null where src == dst
  std::vector<UniqueFd> wake_;
  std::unique_ptr<SleepFlag[]> sleeping_;  // by shard
};

}  // namespace coreshard::msg
