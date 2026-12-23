// How N shards reach each other (spec M4 task 2): one SPSC ring for every ordered pair of shards,
// and one eventfd per shard that its event loop watches. A shard pushes onto ring(me, dst) and
// writes dst's eventfd; dst reads its eventfd, then drains every ring(src, dst).
#pragma once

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

 private:
  std::size_t shards_;
  std::size_t capacity_;
  std::vector<std::unique_ptr<Ring>> rings_;  // [src * shards_ + dst]; null where src == dst
  std::vector<UniqueFd> wake_;
};

}  // namespace coreshard::msg
