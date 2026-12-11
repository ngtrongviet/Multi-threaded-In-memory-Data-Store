// A growable byte buffer for socket I/O: bytes are appended at the back and consumed from the
// front. Each connection owns two, one for the bytes it receives and one for its replies.
#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace coreshard {

// One heap block, split by two cursors:
//
//   0                 read_               write_                capacity_
//   | already consumed |  readable bytes   |   free tail room     |
//
// The readable bytes are always contiguous, so the RESP parser sees one span, and recv() and
// send() each take a single pointer and length.
//
// Invalidation rule: a span or string_view into the buffer stays valid until the next call to
// prepare(), append(), consume() or clear(). The first two may move the bytes; the last two hand
// the space back for reuse.
class Buffer {
 public:
  Buffer() = default;  // allocates nothing until first use

  // Copying a buffer duplicates up to megabytes of bytes; make every copy a visible decision.
  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;

  // A moved-from Buffer is empty and immediately reusable.
  Buffer(Buffer&& other) noexcept
      : data_(std::move(other.data_)),
        capacity_(std::exchange(other.capacity_, 0)),
        read_(std::exchange(other.read_, 0)),
        write_(std::exchange(other.write_, 0)) {}

  Buffer& operator=(Buffer&& other) noexcept {
    data_ = std::move(other.data_);
    capacity_ = std::exchange(other.capacity_, 0);
    read_ = std::exchange(other.read_, 0);
    write_ = std::exchange(other.write_, 0);
    return *this;
  }

  ~Buffer() = default;

  // The bytes appended and not yet consumed.
  [[nodiscard]] std::span<const char> readable() const noexcept {
    return {data_.get() + read_, write_ - read_};
  }
  [[nodiscard]] std::size_t size() const noexcept { return write_ - read_; }
  [[nodiscard]] bool empty() const noexcept { return read_ == write_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  // Drops the first n readable bytes, once they have been parsed or sent.
  void consume(std::size_t n) noexcept {
    assert(n <= size());
    read_ += n;
    if (read_ == write_) {
      read_ = write_ = 0;  // empty: start again at the front, so the same memory is reused
    }
  }

  // Returns at least n writable bytes at the back, for recv() or an encoder to fill. Nothing
  // becomes readable until commit().
  [[nodiscard]] std::span<char> prepare(std::size_t n) {
    if (capacity_ - write_ < n) {
      make_room(n);
    }
    return {data_.get() + write_, capacity_ - write_};
  }

  // Makes the first n prepared bytes readable.
  void commit(std::size_t n) noexcept {
    assert(n <= capacity_ - write_);
    write_ += n;
  }

  void append(std::string_view bytes) {
    std::ranges::copy(bytes, prepare(bytes.size()).data());
    commit(bytes.size());
  }

  // Forgets every readable byte but keeps the memory.
  void clear() noexcept { read_ = write_ = 0; }

 private:
  static constexpr std::size_t kMinCapacity = 4096;
  static constexpr std::size_t kMaxCapacity = std::numeric_limits<std::ptrdiff_t>::max();

  // The slow path of prepare(): slides the readable bytes to the front of the block, or moves
  // them to a bigger one. Afterwards read_ == 0 and there are at least n bytes of tail room.
  void make_room(std::size_t n) {
    const std::size_t live = size();
    if (n > kMaxCapacity - live) {
      throw std::length_error("coreshard::Buffer: requested size is too large");
    }
    // Sliding copies `live` bytes and frees `read_` bytes. Sliding only when it frees at least
    // as much as it copies keeps the work amortised O(1) per byte, even for a big output buffer
    // that a slow client drains a little at a time.
    if (read_ >= live && capacity_ - live >= n) {
      std::copy(data_.get() + read_, data_.get() + write_, data_.get());  // moving left is safe
    } else {
      std::size_t new_capacity = std::max(live + n, kMinCapacity);
      if (capacity_ <= kMaxCapacity / 2) {
        new_capacity = std::max(new_capacity, 2 * capacity_);  // doubling: O(log n) moves
      }
      // "for_overwrite" skips zero-filling: every byte is written before anyone reads it.
      auto bigger = std::make_unique_for_overwrite<char[]>(new_capacity);
      std::copy(data_.get() + read_, data_.get() + write_, bigger.get());
      data_ = std::move(bigger);
      capacity_ = new_capacity;
    }
    read_ = 0;
    write_ = live;
  }

  std::unique_ptr<char[]> data_;
  std::size_t capacity_ = 0;
  std::size_t read_ = 0;   // first readable byte
  std::size_t write_ = 0;  // one past the last readable byte
};

}  // namespace coreshard
