#include <gtest/gtest.h>

#include <cstddef>

#include "trading_common/spin_wait.h"

namespace {

TEST(SpinWaitTest, CpuRelaxCanBeCalledRepeatedly) {
  for (std::size_t index = 0; index < 128; ++index) {
    trading::CpuRelax();
  }
}

TEST(SpinWaitTest, TieredPolicyPausesThenYieldsUntilReset) {
  trading::SpinWait wait(trading::SpinWaitPolicy::kTiered, 3);

  EXPECT_FALSE(wait.Wait());
  EXPECT_FALSE(wait.Wait());
  EXPECT_FALSE(wait.Wait());
  EXPECT_TRUE(wait.Wait());
  EXPECT_TRUE(wait.Wait());

  wait.Reset();
  EXPECT_FALSE(wait.Wait());
  EXPECT_FALSE(wait.Wait());
  EXPECT_FALSE(wait.Wait());
  EXPECT_TRUE(wait.Wait());
}

TEST(SpinWaitTest, TieredPolicyWithZeroLimitYieldsImmediately) {
  trading::SpinWait wait(trading::SpinWaitPolicy::kTiered, 0);

  EXPECT_TRUE(wait.Wait());
}

TEST(SpinWaitTest, PinnedPolicyNeverYields) {
  trading::SpinWait wait(trading::SpinWaitPolicy::kPinnedBusyWait, 0);

  for (std::size_t index = 0; index < 256; ++index) {
    EXPECT_FALSE(wait.Wait());
  }
}

}  // namespace
