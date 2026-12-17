#include "util/fd.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <utility>

namespace {

using coreshard::UniqueFd;

// True if `fd` is an open descriptor in this process.
bool is_open(int fd) { return ::fcntl(fd, F_GETFD) != -1; }

UniqueFd make_fd() { return UniqueFd(::eventfd(0, EFD_CLOEXEC)); }

TEST(UniqueFd, StartsEmpty) {
  const UniqueFd fd;
  EXPECT_FALSE(fd.valid());
  EXPECT_EQ(fd.get(), -1);
}

TEST(UniqueFd, ClosesItsDescriptorWhenDestroyed) {
  int raw = -1;
  {
    const UniqueFd fd = make_fd();
    raw = fd.get();
    ASSERT_TRUE(fd.valid());
    EXPECT_TRUE(is_open(raw));
  }
  EXPECT_FALSE(is_open(raw));
}

TEST(UniqueFd, MovingTransfersOwnership) {
  UniqueFd from = make_fd();
  const int raw = from.get();
  UniqueFd to = std::move(from);
  EXPECT_FALSE(from.valid());  // NOLINT(bugprone-use-after-move): testing the moved-from state
  EXPECT_EQ(to.get(), raw);
  EXPECT_TRUE(is_open(raw));
}

TEST(UniqueFd, MoveAssignmentClosesTheDescriptorItReplaces) {
  UniqueFd target = make_fd();
  const int replaced = target.get();
  UniqueFd source = make_fd();
  const int kept = source.get();
  target = std::move(source);
  EXPECT_FALSE(is_open(replaced));
  EXPECT_EQ(target.get(), kept);
  EXPECT_TRUE(is_open(kept));
}

TEST(UniqueFd, SelfMoveKeepsTheDescriptor) {
  UniqueFd fd = make_fd();
  const int raw = fd.get();
  UniqueFd& alias = fd;
  fd = std::move(alias);
  EXPECT_EQ(fd.get(), raw);
  EXPECT_TRUE(is_open(raw));
}

TEST(UniqueFd, ReleaseHandsOverWithoutClosing) {
  UniqueFd fd = make_fd();
  const int raw = fd.release();
  EXPECT_FALSE(fd.valid());
  EXPECT_TRUE(is_open(raw));
  ::close(raw);
}

TEST(UniqueFd, ResetClosesTheOldDescriptorAndAdoptsTheNew) {
  UniqueFd fd = make_fd();
  const int old = fd.get();
  const int adopted = ::eventfd(0, EFD_CLOEXEC);
  fd.reset(adopted);
  EXPECT_FALSE(is_open(old));
  EXPECT_EQ(fd.get(), adopted);
  fd.reset();
  EXPECT_FALSE(fd.valid());
  EXPECT_FALSE(is_open(adopted));
}

}  // namespace
