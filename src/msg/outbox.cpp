#include "msg/outbox.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <deque>
#include <utility>

namespace coreshard::msg {

Outbox::Outbox(std::size_t self, Mailbox& mailbox, std::size_t overflow_limit,
               bool suppress_wakeups)
    : mailbox_(mailbox),
      self_(self),
      overflow_limit_(overflow_limit),
      suppress_wakeups_(suppress_wakeups),
      overflow_(mailbox.shards()),
      notify_(mailbox.shards(), 0) {}

void Outbox::send(std::size_t dst, Message message) {
  assert(dst != self_ && dst < overflow_.size());
  std::deque<Message>& waiting = overflow_[dst];
  if (waiting.empty() && mailbox_.ring(self_, dst).try_push(std::move(message))) {
    notify_[dst] = 1;
    return;
  }
  // NOLINTNEXTLINE(bugprone-use-after-move): try_push moves only when it succeeds
  waiting.push_back(std::move(message));
  ++waiting_;
}

void Outbox::flush() {
  for (std::size_t dst = 0; dst < overflow_.size(); ++dst) {
    std::deque<Message>& waiting = overflow_[dst];
    if (waiting.empty()) {
      continue;
    }
    Ring& ring = mailbox_.ring(self_, dst);
    while (!waiting.empty() && ring.try_push(std::move(waiting.front()))) {
      waiting.pop_front();
      --waiting_;
      notify_[dst] = 1;
    }
  }
  for (std::size_t dst = 0; dst < notify_.size(); ++dst) {
    if (notify_[dst] == 0) {
      continue;
    }
    notify_[dst] = 0;
    if (suppress_wakeups_) {
      // The producer's side of the handshake (msg/mailbox.h): publish, then look.
      mailbox_.ring(self_, dst).publish_seq_cst();
      if (!mailbox_.sleeping(dst)) {
        continue;  // awake: it drains its rings this iteration or the next without being woken
      }
    }
    mailbox_.notify(dst);
  }
}

bool Outbox::backlogged() const noexcept {
  return std::ranges::any_of(overflow_, [this](const std::deque<Message>& waiting) {
    return waiting.size() > overflow_limit_;
  });
}

}  // namespace coreshard::msg
