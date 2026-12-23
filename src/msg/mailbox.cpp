#include "msg/mailbox.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace coreshard::msg {

Mailbox::Mailbox(std::size_t shards, std::size_t capacity) : shards_(shards), capacity_(capacity) {
  if (shards == 0) {
    throw std::invalid_argument("a mailbox needs at least one shard");
  }
  rings_.resize(shards * shards);
  for (std::size_t src = 0; src < shards; ++src) {
    for (std::size_t dst = 0; dst < shards; ++dst) {
      if (src != dst) {
        rings_[src * shards + dst] = std::make_unique<Ring>(capacity);
      }
    }
  }
  wake_.reserve(shards);
  for (std::size_t i = 0; i < shards; ++i) {
    UniqueFd fd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (!fd.valid()) {
      throw std::system_error(errno, std::generic_category(), "eventfd");
    }
    wake_.push_back(std::move(fd));
  }
}

Ring& Mailbox::ring(std::size_t src, std::size_t dst) noexcept {
  assert(src < shards_ && dst < shards_ && src != dst);
  return *rings_[src * shards_ + dst];
}

void Mailbox::notify(std::size_t shard) const noexcept {
  const std::uint64_t one = 1;
  // Fails only if the counter would overflow (2^64 - 2 unread wake-ups), which can't happen: the
  // owner resets it every time it drains.
  [[maybe_unused]] const ssize_t written = ::write(wake_[shard].get(), &one, sizeof one);
}

void Mailbox::clear(std::size_t shard) const noexcept {
  std::uint64_t count = 0;
  // EAGAIN when nothing was pending: fine, that is the state wanted.
  [[maybe_unused]] const ssize_t got = ::read(wake_[shard].get(), &count, sizeof count);
}

}  // namespace coreshard::msg
