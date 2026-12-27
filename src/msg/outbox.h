// One shard's outgoing messages (spec M4 tasks 6 and 7). Messages go onto the ring to their
// destination at once if it has room; otherwise they wait, in order, in that destination's
// overflow list and are retried every loop iteration. Destinations are woken once per iteration,
// not once per message. Nothing here ever blocks: two shards spinning on each other's full ring
// would deadlock.
#pragma once

#include <cstddef>
#include <deque>
#include <vector>

#include "msg/mailbox.h"
#include "msg/messages.h"

namespace coreshard::msg {

class Outbox {
 public:
  // The outbox of shard `self`. Its overflow is backlogged when one destination's list holds more
  // than `overflow_limit` messages (spec: 10,000). With `suppress_wakeups` (M7, msg/mailbox.h),
  // flush() writes a destination's eventfd only if that shard is about to sleep.
  Outbox(std::size_t self, Mailbox& mailbox, std::size_t overflow_limit,
         bool suppress_wakeups = false);

  // Queues `message` for shard `dst` (not self). Order per destination is kept: once anything for
  // dst is waiting in overflow, later messages for dst wait behind it, even if the ring has room
  // again (invariant 2 needs each pair's messages in FIFO order).
  void send(std::size_t dst, Message message);

  // End of a loop iteration: moves waiting messages onto rings while they have room, then writes
  // the eventfd of every destination that received something since the last flush, once each
  // (with suppress_wakeups: of each such destination that is sleeping).
  void flush();

  // True while any destination's overflow is non-empty: the loop must poll, not sleep, until the
  // rings have room again, since nobody would wake it for that.
  [[nodiscard]] bool waiting() const noexcept { return waiting_ > 0; }

  // True while some destination's overflow holds more than the limit: the shard stops reading its
  // sockets, so TCP slows the clients down (invariant 5).
  [[nodiscard]] bool backlogged() const noexcept;

  [[nodiscard]] std::size_t waiting_messages() const noexcept { return waiting_; }

 private:
  Mailbox& mailbox_;
  std::size_t self_;
  std::size_t overflow_limit_;
  bool suppress_wakeups_;
  std::vector<std::deque<Message>> overflow_;  // by destination
  std::vector<char> notify_;                   // by destination: pushed to since the last flush
  std::size_t waiting_ = 0;                    // messages across all overflow lists
};

}  // namespace coreshard::msg
