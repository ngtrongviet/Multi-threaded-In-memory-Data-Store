// A bounded single-producer/single-consumer ring (spec M4 task 1). Exactly one thread pushes and
// exactly one other thread pops; neither ever blocks or takes a lock. In sn mode there is one ring
// for every ordered pair of shards (msg/mailbox.h).
#pragma once

#include <atomic>
#include <concepts>
#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace coreshard::msg {

// One cache line on x86-64 and most ARM cores. A named constant, not
// std::hardware_destructive_interference_size: GCC warns that its value may change between
// compiler versions (-Winterference-size), and an ABI that shifts with the compiler is worse.
inline constexpr std::size_t kCacheLine = 64;

template <typename T>
  requires std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T> &&
           std::default_initializable<T>
class SpscQueue {
 public:
  // `capacity` must be a power of two of at least 2, so that a slot index is `count & mask`.
  explicit SpscQueue(std::size_t capacity) : slots_(check(capacity)), mask_(capacity - 1) {}

  // A queue is shared by two threads by address; it never moves.
  SpscQueue(const SpscQueue&) = delete;
  SpscQueue& operator=(const SpscQueue&) = delete;
  SpscQueue(SpscQueue&&) = delete;
  SpscQueue& operator=(SpscQueue&&) = delete;
  ~SpscQueue() = default;  // whatever is still queued is destroyed with the slots

  // Producer only. Moves `value` into the ring and returns true, or returns false, leaving `value`
  // untouched, if the ring is full. It never waits.
  [[nodiscard]] bool try_push(T&& value) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);  // only this thread writes it
    if (tail - cached_head_ == capacity()) {
      // The ring looked full. Ask the consumer's counter, not before: reading it pulls in a cache
      // line the consumer keeps writing. Acquire: the consumer has finished with the slot, so
      // overwriting it can't race with its read.
      cached_head_ = head_.load(std::memory_order_acquire);
      if (tail - cached_head_ == capacity()) {
        return false;
      }
    }
    slots_[tail & mask_] = std::move(value);
    tail_.store(tail + 1, std::memory_order_release);  // publishes the slot written above
    return true;
  }

  // Consumer only. Moves the oldest value into `out` and returns true, or returns false if the
  // ring is empty.
  [[nodiscard]] bool try_pop(T& out) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);  // only this thread writes it
    if (head == cached_tail_) {
      // Looked empty: ask the producer. Acquire pairs with the release in try_push, so the slot's
      // contents are visible before they are read.
      cached_tail_ = tail_.load(std::memory_order_acquire);
      if (head == cached_tail_) {
        return false;
      }
    }
    out = std::move(slots_[head & mask_]);
    head_.store(head + 1, std::memory_order_release);  // hands the slot back to the producer
    return true;
  }

  [[nodiscard]] std::size_t capacity() const noexcept { return mask_ + 1; }

  // Wake-up suppression's handshake (msg/mailbox.h, M7) needs one seq_cst operation on each side.
  //
  // Producer only, after its pushes: a seq_cst read-modify-write that rewrites the tail with its
  // own value. try_push's release stores are outside the single total order of seq_cst
  // operations; this puts every push so far into it, after the pushes and before whatever
  // seq_cst operation this thread does next.
  void publish_seq_cst() noexcept { tail_.fetch_add(0, std::memory_order_seq_cst); }

  // Consumer only: true if nothing waits, read from the producer's counter with a seq_cst load
  // (not from the cached copy that try_pop keeps).
  [[nodiscard]] bool empty_seq_cst() const noexcept {
    return head_.load(std::memory_order_relaxed) == tail_.load(std::memory_order_seq_cst);
  }

 private:
  static std::size_t check(std::size_t capacity) {
    if (capacity < 2 || (capacity & (capacity - 1)) != 0) {
      throw std::invalid_argument("SpscQueue capacity must be a power of two of at least 2");
    }
    return capacity;
  }

  // The counters only grow; a slot is `count & mask_`. 64-bit counters can't wrap in practice
  // (at a billion pushes a second, in 584 years), so full is `tail - head == capacity`.
  //
  // Two cache lines, each written by one thread only. The producer's line holds tail_, which it
  // writes on every push, and cached_head_, its last reading of head_; the consumer's line is the
  // mirror image. A thread reads the other's line only when its cached counter says full or empty,
  // so in steady state each line stays in its owner's cache instead of bouncing between cores.
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};  // producer writes, consumer reads
  std::size_t cached_head_ = 0;                           // producer only
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};  // consumer writes, producer reads
  std::size_t cached_tail_ = 0;                           // consumer only
  alignas(kCacheLine) std::vector<T> slots_;  // never resized: its pointer is read-only after this
  std::size_t mask_;
};

}  // namespace coreshard::msg
