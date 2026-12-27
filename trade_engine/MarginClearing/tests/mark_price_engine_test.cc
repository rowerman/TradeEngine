#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "margin/mark_price_engine.h"
#include "margin/types.h"

namespace {

using margin::kBpsScale;
using margin::kClearingScale;
using margin::MarkPriceConfig;
using margin::MarkPriceEngine;
using margin::MarkPriceStatus;
using margin::MarkPriceUpdate;
using margin::Price;

constexpr Price S = kClearingScale;

TEST(MarkPriceEngineTest, FirstUpdateSetsEwmaAndMedian) {
  MarkPriceEngine engine;
  ASSERT_TRUE(engine.config().IsValid());
  EXPECT_FALSE(engine.initialized());

  const Price index = 100 * S;
  const Price last = 100 * S + 20'000'000;  // +0.2
  const MarkPriceUpdate update = engine.Update(index, last);
  EXPECT_EQ(update.status, MarkPriceStatus::kOk);
  EXPECT_EQ(update.index_price, index);
  EXPECT_EQ(update.last_price, last);
  EXPECT_EQ(update.ewma_basis, 20'000'000);
  EXPECT_EQ(update.clamped_basis, 20'000'000);
  EXPECT_EQ(update.mark_price, last);

  EXPECT_TRUE(engine.initialized());
  EXPECT_EQ(engine.last_mark_price(), last);
  EXPECT_EQ(engine.last_index_price(), index);
  EXPECT_EQ(engine.ewma_basis(), 20'000'000);
}

TEST(MarkPriceEngineTest, DownwardFiftyPercentSpikeIsFiltered) {
  // index = 100, last = 50 (-50% isolated spike). max_basis = 5 (500 bps),
  // so fair = 95 and median(100, 50, 95) = 95.
  MarkPriceEngine engine;
  const Price index = 100 * S;
  const Price last = 50 * S;
  const Price max_basis = 5 * S;

  const MarkPriceUpdate update = engine.Update(index, last);
  ASSERT_EQ(update.status, MarkPriceStatus::kOk);
  EXPECT_EQ(update.clamped_basis, -max_basis);
  EXPECT_EQ(update.ewma_basis, -max_basis);
  EXPECT_EQ(update.mark_price, index - max_basis);
  EXPECT_LE(index - update.mark_price, max_basis);
  EXPECT_EQ(engine.ewma_basis(), -max_basis);

  // Following normal update recovers smoothly instead of staying pinned by a
  // poisoned EWMA: ewma = (2000*0 + 8000*(-5)) / 10000 = -4.
  const MarkPriceUpdate recovery = engine.Update(index, index);
  ASSERT_EQ(recovery.status, MarkPriceStatus::kOk);
  EXPECT_EQ(recovery.ewma_basis, -4 * S);
  EXPECT_EQ(recovery.mark_price, index);
  EXPECT_GE(recovery.ewma_basis, -max_basis);
}

TEST(MarkPriceEngineTest, UpwardFiftyPercentSpikeIsFiltered) {
  // index = 100, last = 150 (+50% isolated spike). max_basis = 5,
  // fair = 105, median(100, 150, 105) = 105.
  MarkPriceEngine engine;
  const Price index = 100 * S;
  const Price last = 150 * S;
  const Price max_basis = 5 * S;

  const MarkPriceUpdate update = engine.Update(index, last);
  ASSERT_EQ(update.status, MarkPriceStatus::kOk);
  EXPECT_EQ(update.clamped_basis, max_basis);
  EXPECT_EQ(update.ewma_basis, max_basis);
  EXPECT_EQ(update.mark_price, index + max_basis);
  EXPECT_LE(update.mark_price - index, max_basis);
  EXPECT_EQ(engine.ewma_basis(), max_basis);
}

TEST(MarkPriceEngineTest, TrueMinus35PercentGapFollowsImmediatelyBothDrop) {
  MarkPriceEngine engine;
  const Price pre = 100 * S;
  ASSERT_EQ(engine.Update(pre, pre).status, MarkPriceStatus::kOk);

  const Price gap = 65 * S;  // -35%
  const MarkPriceUpdate update = engine.Update(gap, gap);
  ASSERT_EQ(update.status, MarkPriceStatus::kOk);
  EXPECT_EQ(update.index_price, gap);
  EXPECT_EQ(update.last_price, gap);
  EXPECT_EQ(update.mark_price, gap);
  EXPECT_EQ(update.ewma_basis, 0);
  EXPECT_EQ(engine.last_mark_price(), gap);
}

TEST(MarkPriceEngineTest, TrueMinus35PercentGapFollowsImmediatelyWithLaggingLast) {
  MarkPriceEngine engine;
  const Price pre = 100 * S;
  ASSERT_EQ(engine.Update(pre, pre).status, MarkPriceStatus::kOk);

  // index drops -35%, last lags at the old price 100.
  const Price gap_index = 65 * S;
  const Price lagging_last = 100 * S;
  const Price max_basis = 65 * S * 500 / 10'000;  // 3.25
  const Price expected_ewma = 2'000 * max_basis / 10'000;  // 0.65
  const Price fair = gap_index + expected_ewma;

  const MarkPriceUpdate update = engine.Update(gap_index, lagging_last);
  ASSERT_EQ(update.status, MarkPriceStatus::kOk);
  EXPECT_EQ(update.index_price, gap_index);
  EXPECT_EQ(update.clamped_basis, expected_ewma);
  EXPECT_EQ(update.ewma_basis, expected_ewma);
  EXPECT_EQ(update.mark_price, fair);
  // Mark follows the index gap immediately rather than lagging near 100.
  EXPECT_LT(update.mark_price, 70 * S);
  EXPECT_LE(update.mark_price - gap_index, max_basis);
}

TEST(MarkPriceEngineTest, GradualBasisConvergence) {
  MarkPriceEngine engine;
  const Price index = 100 * S;

  const MarkPriceUpdate u1 = engine.Update(index, 101 * S);
  ASSERT_EQ(u1.status, MarkPriceStatus::kOk);
  EXPECT_EQ(u1.ewma_basis, S);
  EXPECT_EQ(u1.mark_price, 101 * S);

  // ewma = (2000*2S + 8000*1S) / 10000 = 1.2S; fair = 101.2S,
  // median(100S, 102S, 101.2S) = 101.2S.
  const MarkPriceUpdate u2 = engine.Update(index, 102 * S);
  ASSERT_EQ(u2.status, MarkPriceStatus::kOk);
  EXPECT_EQ(u2.ewma_basis, 120'000'000);
  EXPECT_EQ(u2.clamped_basis, 120'000'000);
  EXPECT_EQ(u2.mark_price, 101 * S + 20'000'000);

  // ewma = (2000*2S + 8000*1.2S) / 10000 = 1.36S; fair = 101.36S.
  const MarkPriceUpdate u3 = engine.Update(index, 102 * S);
  ASSERT_EQ(u3.status, MarkPriceStatus::kOk);
  EXPECT_EQ(u3.ewma_basis, 136'000'000);
  EXPECT_EQ(u3.mark_price, 101 * S + 36'000'000);

  EXPECT_LT(u1.ewma_basis, u2.ewma_basis);
  EXPECT_LT(u2.ewma_basis, u3.ewma_basis);
  EXPECT_LT(u3.ewma_basis, 2 * S);

  MarkPriceUpdate last_update = u3;
  for (int i = 0; i < 100; ++i) {
    last_update = engine.Update(index, 102 * S);
    ASSERT_EQ(last_update.status, MarkPriceStatus::kOk);
  }
  EXPECT_LE(last_update.ewma_basis, 2 * S);
  EXPECT_GE(last_update.ewma_basis, 2 * S - 10);
  EXPECT_GT(last_update.ewma_basis, u3.ewma_basis);
}

TEST(MarkPriceEngineTest, MedianReturnsLastWhenBetweenIndexAndFair) {
  MarkPriceEngine engine;
  const Price index = 100 * S;
  ASSERT_EQ(engine.Update(index, 101 * S).status, MarkPriceStatus::kOk);

  // ewma_basis = (2000*0.5S + 8000*1S) / 10000 = 0.9S, fair = 100.9S.
  const MarkPriceUpdate update = engine.Update(index, 100 * S + 50'000'000);
  ASSERT_EQ(update.status, MarkPriceStatus::kOk);
  EXPECT_EQ(update.ewma_basis, 90'000'000);
  EXPECT_EQ(update.clamped_basis, 90'000'000);
  EXPECT_EQ(update.mark_price, 100 * S + 50'000'000);
}

TEST(MarkPriceEngineTest, ZeroMaxBasisPinsFairPriceToIndex) {
  MarkPriceConfig config;
  config.max_basis_bps = 0;
  ASSERT_TRUE(config.IsValid());
  MarkPriceEngine engine(config);
  const Price index = 100 * S;

  const MarkPriceUpdate up = engine.Update(index, 150 * S);
  ASSERT_EQ(up.status, MarkPriceStatus::kOk);
  EXPECT_EQ(up.ewma_basis, 0);
  EXPECT_EQ(up.clamped_basis, 0);
  EXPECT_EQ(up.mark_price, index);

  const MarkPriceUpdate down = engine.Update(index, 50 * S);
  ASSERT_EQ(down.status, MarkPriceStatus::kOk);
  EXPECT_EQ(down.ewma_basis, 0);
  EXPECT_EQ(down.clamped_basis, 0);
  EXPECT_EQ(down.mark_price, index);
}

TEST(MarkPriceEngineTest, EwmaTruncatesTowardZero) {
  MarkPriceConfig config;
  config.ewma_alpha_bps = 3333;
  config.max_basis_bps = 1000;
  ASSERT_TRUE(config.IsValid());
  MarkPriceEngine engine(config);
  const Price index = 100 * S;

  // First update sets ewma_basis = +1.
  const MarkPriceUpdate u1 = engine.Update(index, index + 1);
  ASSERT_EQ(u1.status, MarkPriceStatus::kOk);
  EXPECT_EQ(u1.ewma_basis, 1);

  // (3333 * -1 + 6667 * 1) / 10000 = 3334 / 10000. Truncation toward zero
  // yields 0 (floor rounding would yield -1).
  const MarkPriceUpdate u2 = engine.Update(index, index - 1);
  ASSERT_EQ(u2.status, MarkPriceStatus::kOk);
  EXPECT_EQ(u2.ewma_basis, 0);
  EXPECT_EQ(engine.ewma_basis(), 0);
}

TEST(MarkPriceEngineTest, InvalidConfigRejectedWithoutStateChange) {
  const MarkPriceConfig invalids[] = {
      {0, 500},       {10001, 500}, {-1, 500},
      {2000, -1},     {2000, 10000},
  };
  for (const MarkPriceConfig& config : invalids) {
    EXPECT_FALSE(config.IsValid());
    MarkPriceEngine engine(config);
    const MarkPriceUpdate update = engine.Update(100 * S, 100 * S);
    EXPECT_EQ(update.status, MarkPriceStatus::kInvalidConfig);
    EXPECT_EQ(update.mark_price, 0);
    EXPECT_EQ(update.index_price, 0);
    EXPECT_EQ(update.last_price, 0);
    EXPECT_FALSE(engine.initialized());
    EXPECT_EQ(engine.last_mark_price(), 0);
    EXPECT_EQ(engine.last_index_price(), 0);
    EXPECT_EQ(engine.ewma_basis(), 0);
  }

  // Boundary configs are valid.
  MarkPriceConfig low_bound;
  low_bound.ewma_alpha_bps = 1;
  low_bound.max_basis_bps = 0;
  EXPECT_TRUE(low_bound.IsValid());
  MarkPriceConfig high_bound;
  high_bound.ewma_alpha_bps = kBpsScale;
  high_bound.max_basis_bps = kBpsScale - 1;
  EXPECT_TRUE(high_bound.IsValid());
}

TEST(MarkPriceEngineTest, InvalidPricesRejectedWithoutStateChange) {
  MarkPriceEngine engine;
  EXPECT_EQ(engine.Update(0, 100 * S).status, MarkPriceStatus::kInvalidPrice);
  EXPECT_EQ(engine.Update(100 * S, 0).status, MarkPriceStatus::kInvalidPrice);
  EXPECT_EQ(engine.Update(-1, 100 * S).status, MarkPriceStatus::kInvalidPrice);
  EXPECT_EQ(engine.Update(100 * S, -1).status, MarkPriceStatus::kInvalidPrice);
  EXPECT_FALSE(engine.initialized());
  EXPECT_EQ(engine.last_mark_price(), 0);
  EXPECT_EQ(engine.last_index_price(), 0);
  EXPECT_EQ(engine.ewma_basis(), 0);

  const MarkPriceUpdate ok = engine.Update(100 * S, 101 * S);
  ASSERT_EQ(ok.status, MarkPriceStatus::kOk);
  const bool initialized = engine.initialized();
  const Price mark = engine.last_mark_price();
  const Price index = engine.last_index_price();
  const Price ewma = engine.ewma_basis();

  const MarkPriceUpdate bad0 = engine.Update(0, 100 * S);
  EXPECT_EQ(bad0.status, MarkPriceStatus::kInvalidPrice);
  EXPECT_EQ(bad0.mark_price, 0);
  const MarkPriceUpdate bad1 = engine.Update(100 * S, 0);
  EXPECT_EQ(bad1.status, MarkPriceStatus::kInvalidPrice);
  const MarkPriceUpdate bad2 = engine.Update(-100 * S, 100 * S);
  EXPECT_EQ(bad2.status, MarkPriceStatus::kInvalidPrice);
  const MarkPriceUpdate bad3 = engine.Update(100 * S, std::numeric_limits<Price>::min());
  EXPECT_EQ(bad3.status, MarkPriceStatus::kInvalidPrice);

  EXPECT_EQ(engine.initialized(), initialized);
  EXPECT_EQ(engine.last_mark_price(), mark);
  EXPECT_EQ(engine.last_index_price(), index);
  EXPECT_EQ(engine.ewma_basis(), ewma);
}

TEST(MarkPriceEngineTest, VeryLargePricesNearInt64MaxNoOverflowUb) {
  const Price max_price = std::numeric_limits<Price>::max();

  {
    MarkPriceEngine engine;
    const MarkPriceUpdate update = engine.Update(max_price, max_price);
    ASSERT_EQ(update.status, MarkPriceStatus::kOk);
    EXPECT_EQ(update.ewma_basis, 0);
    EXPECT_EQ(update.clamped_basis, 0);
    EXPECT_EQ(update.mark_price, max_price);
    EXPECT_EQ(engine.last_mark_price(), max_price);
  }

  {
    MarkPriceEngine engine;
    const Price last = max_price / 2;
    const Price max_basis = 461'168'601'842'738'790LL;  // INT64_MAX * 500 / 10000
    const Price expected_fair = max_price - max_basis;
    const MarkPriceUpdate update = engine.Update(max_price, last);
    ASSERT_EQ(update.status, MarkPriceStatus::kOk);
    EXPECT_EQ(update.ewma_basis, -max_basis);
    EXPECT_EQ(update.clamped_basis, -max_basis);
    EXPECT_EQ(update.mark_price, expected_fair);
    EXPECT_GT(update.mark_price, 0);
  }
}

TEST(MarkPriceEngineTest, OverflowReturnsErrorAndLeavesStateUntouched) {
  MarkPriceEngine engine;
  const Price index1 = 1'000'000'000'000'000'000LL;
  const Price basis = 50'000'000'000'000'000LL;  // 5% of index1
  const Price last1 = index1 + basis;
  const MarkPriceUpdate ok = engine.Update(index1, last1);
  ASSERT_EQ(ok.status, MarkPriceStatus::kOk);
  EXPECT_EQ(ok.ewma_basis, basis);
  EXPECT_EQ(ok.mark_price, last1);

  const Price max_price = std::numeric_limits<Price>::max();
  // ewma stays positive (0.8 * 5e16 = 4e16) while index jumps to INT64_MAX,
  // so index + clamped_basis overflows int64_t.
  const MarkPriceUpdate overflow = engine.Update(max_price, max_price);
  EXPECT_EQ(overflow.status, MarkPriceStatus::kOverflow);
  EXPECT_EQ(overflow.mark_price, 0);
  EXPECT_TRUE(engine.initialized());
  EXPECT_EQ(engine.last_mark_price(), last1);
  EXPECT_EQ(engine.last_index_price(), index1);
  EXPECT_EQ(engine.ewma_basis(), basis);

  // Engine remains usable after a rejected overflow update.
  const MarkPriceUpdate next = engine.Update(index1, index1);
  ASSERT_EQ(next.status, MarkPriceStatus::kOk);
  EXPECT_EQ(next.ewma_basis, 40'000'000'000'000'000LL);
  EXPECT_EQ(next.mark_price, index1);
}

TEST(MarkPriceEngineTest, ResetRestoresUninitializedState) {
  MarkPriceConfig config;
  config.ewma_alpha_bps = 2000;
  config.max_basis_bps = 500;
  MarkPriceEngine engine(config);

  ASSERT_EQ(engine.Update(100 * S, 101 * S).status, MarkPriceStatus::kOk);
  ASSERT_TRUE(engine.initialized());
  ASSERT_EQ(engine.ewma_basis(), S);

  engine.Reset();
  EXPECT_FALSE(engine.initialized());
  EXPECT_EQ(engine.last_mark_price(), 0);
  EXPECT_EQ(engine.last_index_price(), 0);
  EXPECT_EQ(engine.ewma_basis(), 0);
  EXPECT_EQ(engine.config().ewma_alpha_bps, 2000);
  EXPECT_EQ(engine.config().max_basis_bps, 500);

  // After Reset, the next update behaves as the first update (no smoothing
  // against the stale pre-reset EWMA).
  const MarkPriceUpdate update = engine.Update(100 * S, 102 * S);
  ASSERT_EQ(update.status, MarkPriceStatus::kOk);
  EXPECT_EQ(update.ewma_basis, 2 * S);
  EXPECT_TRUE(engine.initialized());
}

}  // namespace
