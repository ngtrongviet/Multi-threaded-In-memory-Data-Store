// RAII ownership of a POSIX file descriptor: sockets, the epoll instance, the signalfd.
#pragma once

#include <unistd.h>

#include <utility>

namespace coreshard {

// Owns one file descriptor and closes it exactly once: when the owner is destroyed, reset() or
// assigned another descriptor. Move-only, like std::unique_ptr, because two owners would close
// the same number twice, and the second close() could hit an unrelated file that reused it.
class UniqueFd {
 public:
  UniqueFd() noexcept = default;
  explicit UniqueFd(int fd) noexcept : fd_(fd) {}

  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;

  UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  UniqueFd& operator=(UniqueFd&& other) noexcept {
    reset(std::exchange(other.fd_, -1));  // safe for self-move: the descriptor is taken first
    return *this;
  }

  ~UniqueFd() { reset(); }

  // The descriptor, or -1 if there is none. The caller must not close it.
  [[nodiscard]] int get() const noexcept { return fd_; }
  [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

  // Gives up ownership without closing, returning the descriptor.
  [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }

  // Closes the current descriptor, if any, and takes ownership of `fd`. close()'s result is
  // deliberately ignored: on Linux the descriptor is released even when close() reports an
  // error, EINTR included, so retrying could close a descriptor another thread just opened.
  void reset(int fd = -1) noexcept {
    const int old = std::exchange(fd_, fd);
    if (old >= 0) {
      ::close(old);
    }
  }

 private:
  int fd_ = -1;
};

}  // namespace coreshard
