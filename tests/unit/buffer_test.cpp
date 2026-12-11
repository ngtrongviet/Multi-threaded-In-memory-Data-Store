#include "util/buffer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

using coreshard::Buffer;

std::string_view Text(const Buffer& buffer) {
  const auto bytes = buffer.readable();
  return {bytes.data(), bytes.size()};
}

TEST(Buffer, StartsEmptyWithoutAllocating) {
  const Buffer buffer;
  EXPECT_TRUE(buffer.empty());
  EXPECT_EQ(buffer.size(), 0U);
  EXPECT_EQ(buffer.capacity(), 0U);
  EXPECT_TRUE(buffer.readable().empty());
}

TEST(Buffer, ConsumesFromTheFrontInAppendOrder) {
  Buffer buffer;
  buffer.append("hello ");
  buffer.append("world");
  EXPECT_EQ(Text(buffer), "hello world");
  buffer.consume(6);
  EXPECT_EQ(Text(buffer), "world");
  buffer.consume(5);
  EXPECT_TRUE(buffer.empty());
}

TEST(Buffer, PrepareAndCommitWorkLikeRecv) {
  constexpr std::size_t kChunk = std::size_t{64} * 1024;  // what a connection asks for per recv()
  constexpr std::string_view kWire = "*1\r\n$4\r\nPING\r\n";
  Buffer buffer;
  const auto space = buffer.prepare(kChunk);
  ASSERT_GE(space.size(), kChunk);
  std::ranges::copy(kWire, space.begin());
  EXPECT_TRUE(buffer.empty());  // written, but not readable until commit()
  buffer.commit(kWire.size());
  EXPECT_EQ(Text(buffer), kWire);
}

TEST(Buffer, ConsumingEverythingReusesTheSameMemory) {
  Buffer buffer;
  buffer.append(std::string(100, 'x'));
  const char* const front = buffer.readable().data();
  buffer.consume(100);
  buffer.append("y");
  EXPECT_EQ(buffer.readable().data(), front);  // back at the front of the same block
}

TEST(Buffer, SlidesBytesForwardInsteadOfGrowingWhenThatIsCheap) {
  Buffer buffer;
  (void)buffer.prepare(4096);  // the first allocation is exactly the 4 KiB minimum
  ASSERT_EQ(buffer.capacity(), 4096U);
  buffer.append(std::string(3000, 'a'));
  buffer.consume(2000);                   // 2000 free bytes at the front, 1000 still readable
  buffer.append(std::string(2000, 'b'));  // only 1096 bytes of tail room, but sliding frees 2000
  EXPECT_EQ(buffer.capacity(), 4096U);    // no new block
  EXPECT_EQ(Text(buffer), std::string(1000, 'a') + std::string(2000, 'b'));
}

TEST(Buffer, GrowsByDoublingAndKeepsItsContent) {
  Buffer buffer;
  std::string expected;
  std::size_t capacity = buffer.capacity();
  std::size_t reallocations = 0;
  for (int i = 0; i < 1024; ++i) {  // 1 MiB in 1 KiB appends
    const std::string chunk(1024, static_cast<char>('a' + i % 26));
    buffer.append(chunk);
    expected += chunk;
    if (buffer.capacity() != capacity) {
      capacity = buffer.capacity();
      ++reallocations;
    }
  }
  EXPECT_EQ(Text(buffer), expected);
  EXPECT_EQ(reallocations, 9U);  // 4, 8, 16, ... 1024 KiB: one move per doubling, not per append
}

TEST(Buffer, StreamsBytesInOrderThroughSlidesAndGrowth) {
  // A producer appends odd-sized chunks while a consumer drains other odd-sized chunks, as recv()
  // and the parser will. Every byte must come out exactly as and where it went in.
  constexpr std::size_t kTotal = std::size_t{8} << 20;  // 8 MiB
  auto byte_at = [](std::size_t i) { return static_cast<char>(i * 131 % 251); };
  Buffer buffer;
  std::size_t produced = 0;
  std::size_t consumed = 0;
  while (consumed < kTotal) {
    if (produced < kTotal) {
      const std::size_t n = std::min<std::size_t>(7919, kTotal - produced);
      const auto space = buffer.prepare(n);
      for (std::size_t i = 0; i < n; ++i) {
        space[i] = byte_at(produced + i);
      }
      buffer.commit(n);
      produced += n;
    }
    const std::size_t n = std::min<std::size_t>(5003, buffer.size());
    const auto bytes = buffer.readable();
    for (std::size_t i = 0; i < n; ++i) {
      if (bytes[i] != byte_at(consumed + i)) {
        FAIL() << "byte " << consumed + i << " came out wrong";
      }
    }
    buffer.consume(n);
    consumed += n;
  }
  EXPECT_TRUE(buffer.empty());
}

TEST(Buffer, MoveLeavesTheSourceEmptyAndReusable) {
  Buffer source;
  source.append("payload");
  Buffer target = std::move(source);
  EXPECT_EQ(Text(target), "payload");
  // Reading a moved-from object is usually a bug, which is why clang-tidy flags it. Here the
  // moved-from state is part of Buffer's contract, so the test reads it on purpose.
  EXPECT_TRUE(source.empty());  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(source.capacity(), 0U);
  source.append("again");
  EXPECT_EQ(Text(source), "again");

  Buffer other;
  other.append("second");
  target = std::move(other);
  EXPECT_EQ(Text(target), "second");
}

TEST(Buffer, ClearForgetsTheBytesButKeepsTheMemory) {
  Buffer buffer;
  buffer.append("abc");
  const std::size_t capacity = buffer.capacity();
  buffer.clear();
  EXPECT_TRUE(buffer.empty());
  EXPECT_EQ(buffer.capacity(), capacity);
}

TEST(Buffer, RejectsSizesNoBlockCouldHold) {
  Buffer buffer;
  buffer.append("x");
  EXPECT_THROW((void)buffer.prepare(std::numeric_limits<std::size_t>::max()), std::length_error);
  EXPECT_EQ(Text(buffer), "x");  // left intact
}

}  // namespace
