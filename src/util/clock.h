// Wall-clock time for key expiry, in milliseconds since the Unix epoch (spec M1 task 8).
#pragma once

#include <chrono>
#include <cstdint>

namespace coreshard {

// Where expiry decisions get "now". Commands read the time through this interface, so command
// tests can use a FakeClock while the server uses a RealClock.
//
// Time is an int64 count of Unix milliseconds rather than a std::chrono type: expiry times arrive
// and leave as RESP integers (EXPIRE, PTTL), Redis keeps them the same way, and the _ms suffix
// carries the unit. std::chrono is used where the time is actually read.
class Clock {
 public:
  Clock() = default;
  Clock(const Clock&) = delete;  // shared by reference, never copied
  Clock& operator=(const Clock&) = delete;
  virtual ~Clock() = default;

  [[nodiscard]] virtual std::int64_t now_ms() const = 0;
};

// The server's clock. It reads CLOCK_REALTIME (std::chrono::system_clock on Linux) only when the
// event loop calls update(), once per iteration, and now_ms() returns that reading: every command
// in an iteration sees the same instant, and asking for the time costs nothing. Real time can
// jump (NTP, an administrator); that's acceptable for absolute expiry times, which Redis keeps in
// real time too. Intervals and time budgets (M5) will use a monotonic clock instead.
class RealClock final : public Clock {
 public:
  RealClock() noexcept { update(); }

  void update() noexcept {
    using std::chrono::duration_cast;
    using std::chrono::milliseconds;
    now_ms_ =
        duration_cast<milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  }

  [[nodiscard]] std::int64_t now_ms() const override { return now_ms_; }

 private:
  std::int64_t now_ms_ = 0;
};

// A clock that moves only when a test moves it. It starts at a realistic time rather than at 0,
// so that "now minus a TTL" can't come out negative, which expiry code reads as "no expiry".
class FakeClock final : public Clock {
 public:
  static constexpr std::int64_t kStartMs = 1'700'000'000'000;  // 14 Nov 2023, 22:13:20 UTC

  explicit FakeClock(std::int64_t start_ms = kStartMs) noexcept : now_ms_(start_ms) {}

  [[nodiscard]] std::int64_t now_ms() const override { return now_ms_; }
  void advance_ms(std::int64_t ms) noexcept { now_ms_ += ms; }
  void set_ms(std::int64_t now_ms) noexcept { now_ms_ = now_ms; }

 private:
  std::int64_t now_ms_;
};

}  // namespace coreshard
