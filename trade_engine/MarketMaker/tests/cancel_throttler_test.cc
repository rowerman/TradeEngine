#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "mm/cancel_throttler.h"

namespace {

using mm::CancelPriority;
using mm::CancelRateThrottler;
using mm::CancelThrottlerConfig;
using mm::IsExemptPriority;
using mm::ThrottleDecision;

constexpr std::uint64_t kWindowNs = 1'000'000'000ULL;

TEST(CancelThrottlerTest, DefaultConfigAndExemptHelper) {
  const CancelRateThrottler throttler;
  const CancelThrottlerConfig& cfg = throttler.config();
  EXPECT_EQ(cfg.min_reprice_ticks, 1);
  EXPECT_EQ(cfg.tick_size, 100);
  EXPECT_EQ(cfg.window_ns, kWindowNs);
  EXPECT_EQ(cfg.max_cancel_ratio_bps, 8'000u);
  EXPECT_EQ(cfg.min_cancel_ratio_samples, 10u);
  EXPECT_EQ(cfg.max_cancels_per_window, 0u);

  EXPECT_FALSE(IsExemptPriority(CancelPriority::kRoutineQuote));
  EXPECT_TRUE(IsExemptPriority(CancelPriority::kInventoryReducing));
  EXPECT_TRUE(IsExemptPriority(CancelPriority::kToxicFlowDefense));
  EXPECT_TRUE(IsExemptPriority(CancelPriority::kKillSwitch));
}

TEST(CancelThrottlerTest, HysteresisFiltersSubThresholdJitter) {
  CancelRateThrottler throttler;
  // 默认阈值 = 1 tick = 100。
  EXPECT_FALSE(throttler.ShouldReprice(10'000, 10'000));
  EXPECT_FALSE(throttler.ShouldReprice(10'000, 10'050));
  EXPECT_FALSE(throttler.ShouldReprice(10'000, 9'901));
  EXPECT_TRUE(throttler.ShouldReprice(10'000, 10'100));
  EXPECT_TRUE(throttler.ShouldReprice(10'000, 9'900));
  EXPECT_TRUE(throttler.ShouldReprice(10'000, 10'150));

  CancelThrottlerConfig cfg;
  cfg.min_reprice_ticks = 2;
  cfg.tick_size = 100;
  CancelRateThrottler wider(cfg);
  EXPECT_FALSE(wider.ShouldReprice(10'000, 10'100));
  EXPECT_TRUE(wider.ShouldReprice(10'000, 10'200));
  EXPECT_FALSE(wider.ShouldReprice(10'000, 10'000));

  // 阈值配置无效时退化为仅判断价差非零。
  CancelThrottlerConfig invalid;
  invalid.tick_size = 0;
  CancelRateThrottler degenerate(invalid);
  EXPECT_FALSE(degenerate.ShouldReprice(10'000, 10'000));
  EXPECT_TRUE(degenerate.ShouldReprice(10'000, 10'001));
}

TEST(CancelThrottlerTest, HysteresisBypassedByExemptPriorities) {
  CancelRateThrottler throttler;
  for (const CancelPriority priority :
       {CancelPriority::kInventoryReducing,
        CancelPriority::kToxicFlowDefense,
        CancelPriority::kKillSwitch}) {
    EXPECT_TRUE(throttler.ShouldReprice(10'000, 10'000, priority));
    EXPECT_TRUE(throttler.ShouldReprice(10'000, 10'001, priority));
    EXPECT_TRUE(throttler.ShouldReprice(10'000, 9'999, priority));
  }
}

TEST(CancelThrottlerTest, BelowMinSamplesAllowsRoutineCancelAtFullRatio) {
  CancelRateThrottler throttler;
  const std::uint64_t now = 1'000;
  // 9 笔样本时，100% 报撤比仍放行。
  for (int i = 0; i < 8; ++i) {
    throttler.RecordCancel(now);
  }
  EXPECT_EQ(throttler.CheckCancel(now), ThrottleDecision::kAllow);

  // 第 9 笔撤单记录后，prospective = 10 达到样本阈值，100% 报撤比被拦截。
  throttler.RecordCancel(now);
  EXPECT_EQ(throttler.CheckCancel(now), ThrottleDecision::kBlockCancelRatio);
}

TEST(CancelThrottlerTest, AtOrAboveMinSamplesEnforcesCancelRatioCap) {
  CancelRateThrottler throttler;
  const std::uint64_t now = 2'000;
  for (int i = 0; i < 10; ++i) {
    throttler.RecordNewOrder(now);
  }
  // 10 单 7 撤：prospective = 8，80000 == 80000，恰好 80% 放行。
  for (int i = 0; i < 7; ++i) {
    throttler.RecordCancel(now);
  }
  EXPECT_EQ(throttler.CheckCancel(now), ThrottleDecision::kAllow);

  // 再记录 1 撤后 prospective = 9，90000 > 80000，超 80% 被拦截。
  throttler.RecordCancel(now);
  EXPECT_EQ(throttler.CheckCancel(now), ThrottleDecision::kBlockCancelRatio);

  // 增加更多新单后报撤比回落，恢复放行。
  for (int i = 0; i < 5; ++i) {
    throttler.RecordNewOrder(now);
  }
  EXPECT_EQ(throttler.CheckCancel(now), ThrottleDecision::kAllow);
}

TEST(CancelThrottlerTest, SlidingWindowExpiryRestoresRoutineCancels) {
  CancelRateThrottler throttler;
  const std::uint64_t t0 = 10'000;
  for (int i = 0; i < 10; ++i) {
    throttler.RecordNewOrder(t0);
  }
  for (int i = 0; i < 9; ++i) {
    throttler.RecordCancel(t0);
  }
  EXPECT_EQ(throttler.CheckCancel(t0),
            ThrottleDecision::kBlockCancelRatio);

  // 窗口内仍被拦截。
  EXPECT_EQ(throttler.CheckCancel(t0 + kWindowNs / 2),
            ThrottleDecision::kBlockCancelRatio);

  // 推进超过窗口后旧事件过期，恢复放行。
  const std::uint64_t t1 = t0 + kWindowNs + 1;
  EXPECT_EQ(throttler.order_count(t1), 0u);
  EXPECT_EQ(throttler.cancel_count(t1), 0u);
  EXPECT_EQ(throttler.CheckCancel(t1), ThrottleDecision::kAllow);
}

TEST(CancelThrottlerTest, OptionalMaxCancelsPerWindowCap) {
  CancelThrottlerConfig cfg;
  cfg.max_cancels_per_window = 3;
  cfg.min_cancel_ratio_samples = 1'000;  // 隔离报撤比，仅验证笔数上限
  CancelRateThrottler throttler(cfg);
  const std::uint64_t now = 5'000;

  for (int i = 0; i < 2; ++i) {
    throttler.RecordCancel(now);
    EXPECT_EQ(throttler.CheckCancel(now), ThrottleDecision::kAllow);
  }
  throttler.RecordCancel(now);
  EXPECT_EQ(throttler.CheckCancel(now), ThrottleDecision::kBlockRateLimit);

  // 窗口过期后笔数上限重置。
  EXPECT_EQ(throttler.CheckCancel(now + kWindowNs + 1),
            ThrottleDecision::kAllow);
}

TEST(CancelThrottlerTest, AllExemptPrioritiesBypassRatioAndRateCap) {
  CancelThrottlerConfig cfg;
  cfg.max_cancels_per_window = 2;
  CancelRateThrottler throttler(cfg);
  const std::uint64_t now = 7'000;

  for (int i = 0; i < 20; ++i) {
    throttler.RecordNewOrder(now);
  }
  for (int i = 0; i < 20; ++i) {
    throttler.RecordCancel(now);
  }
  // 常规撤单同时触发笔数上限与 100% 报撤比。
  EXPECT_EQ(throttler.CheckCancel(now, CancelPriority::kRoutineQuote),
            ThrottleDecision::kBlockRateLimit);
  EXPECT_EQ(throttler.CheckCancelOrReprice(10'000, 10'000, now),
            ThrottleDecision::kBlockHysteresis);

  for (const CancelPriority priority :
       {CancelPriority::kInventoryReducing,
        CancelPriority::kToxicFlowDefense,
        CancelPriority::kKillSwitch}) {
    EXPECT_EQ(throttler.CheckCancel(now, priority),
              ThrottleDecision::kAllowExempt);
    EXPECT_EQ(throttler.CheckCancelOrReprice(10'000, 10'000, now, priority),
              ThrottleDecision::kAllowExempt);
  }
}

TEST(CancelThrottlerTest, OverflowSafePriceDifference) {
  CancelThrottlerConfig cfg;
  cfg.min_reprice_ticks = 1;
  cfg.tick_size = 100;
  CancelRateThrottler throttler(cfg);

  constexpr trading::Price kMax = std::numeric_limits<trading::Price>::max();
  constexpr trading::Price kMin = std::numeric_limits<trading::Price>::min();
  // 直接 int64 相减会溢出，宽整数差应安全返回 true。
  EXPECT_TRUE(throttler.ShouldReprice(kMax - 10, kMin + 10));
  EXPECT_TRUE(throttler.ShouldReprice(kMin + 10, kMax - 10));
  EXPECT_TRUE(throttler.ShouldReprice(kMax, kMax - 100));
  EXPECT_FALSE(throttler.ShouldReprice(kMax, kMax - 99));

  // 大阈值乘法不溢出。
  CancelThrottlerConfig big;
  big.min_reprice_ticks = std::numeric_limits<trading::Price>::max();
  big.tick_size = std::numeric_limits<trading::Price>::max();
  CancelRateThrottler big_throttler(big);
  EXPECT_FALSE(big_throttler.ShouldReprice(kMax - 1, kMin + 1));
}

TEST(CancelThrottlerTest, NonMonotonicAndSmallNowNsDoNotUnderflow) {
  CancelRateThrottler throttler;
  // now_ns 小于窗口时不发生过期，也不产生无符号下溢。
  throttler.RecordNewOrder(5);
  throttler.RecordCancel(5);
  throttler.RecordNewOrder(3);
  throttler.RecordCancel(1);

  EXPECT_EQ(throttler.order_count(5), 2u);
  EXPECT_EQ(throttler.cancel_count(5), 2u);
  EXPECT_EQ(throttler.order_count(0), 2u);
  EXPECT_EQ(throttler.cancel_count(0), 2u);
  // 总样本取 max(order, cancel) = 2，100% 报撤比。
  EXPECT_EQ(throttler.current_cancel_ratio_bps(5), 10'000u);

  // now_ns = 0 时进行判定同样安全。
  EXPECT_EQ(throttler.CheckCancel(0), ThrottleDecision::kAllow);
}

TEST(CancelThrottlerTest, CombinedCheckOrderingAndInspection) {
  CancelThrottlerConfig cfg;
  // 小样本阈值隔离报撤比验证 CheckCancelOrReprice 的决策分支。
  cfg.min_cancel_ratio_samples = 2;
  cfg.max_cancel_ratio_bps = 5'000;
  CancelRateThrottler throttler(cfg);
  const std::uint64_t now = 9'000;

  throttler.RecordNewOrder(now);
  throttler.RecordCancel(now);
  EXPECT_EQ(throttler.order_count(now), 1u);
  EXPECT_EQ(throttler.cancel_count(now), 1u);
  EXPECT_EQ(throttler.current_cancel_ratio_bps(now), 10'000u);

  // 滞回优先于报撤比：未达价差阈值直接返回 kBlockHysteresis。
  EXPECT_EQ(throttler.CheckCancelOrReprice(10'000, 10'050, now),
            ThrottleDecision::kBlockHysteresis);
  // 达到价差阈值后进入 CheckCancel，触发报撤比拦截。
  EXPECT_EQ(throttler.CheckCancelOrReprice(10'000, 10'100, now),
            ThrottleDecision::kBlockCancelRatio);
  // 补充新单后报撤比回落：4 单 1 撤，prospective = 2，20000 <= 20000 放行。
  throttler.RecordNewOrder(now);
  throttler.RecordNewOrder(now);
  throttler.RecordNewOrder(now);
  EXPECT_EQ(throttler.CheckCancelOrReprice(10'000, 10'100, now),
            ThrottleDecision::kAllow);

  throttler.Reset();
  EXPECT_EQ(throttler.order_count(now), 0u);
  EXPECT_EQ(throttler.cancel_count(now), 0u);
  EXPECT_EQ(throttler.current_cancel_ratio_bps(now), 0u);
  EXPECT_EQ(throttler.CheckCancelOrReprice(10'000, 10'100, now),
            ThrottleDecision::kAllow);
}

TEST(CancelThrottlerTest, OutOfOrderInsertsStaySortedForPrune) {
  CancelThrottlerConfig cfg;
  cfg.max_cancels_per_window = 2;
  cfg.min_cancel_ratio_samples = 100;
  CancelRateThrottler throttler(cfg);

  const std::uint64_t t_old = 10'000;
  const std::uint64_t t_new = t_old + 500;
  // 先插入较新时间戳，再乱序插入较旧时间戳。
  throttler.RecordCancel(t_new);
  throttler.RecordCancel(t_old);

  // now 越过 t_old + window，但未越过 t_new + window。
  const std::uint64_t now = t_old + kWindowNs + 1;
  ASSERT_GT(now, t_old + kWindowNs);
  ASSERT_LT(now, t_new + kWindowNs);

  EXPECT_EQ(throttler.cancel_count(now), 1u);
  // 若 t_old 未被正确排序淘汰，deque.size() 仍为 2，此处会误判 kBlockRateLimit。
  EXPECT_EQ(throttler.CheckCancel(now), ThrottleDecision::kAllow);
}

TEST(CancelThrottlerTest, ExactExpiryBoundaryIsTranslationInvariant) {
  CancelRateThrottler throttler;

  throttler.RecordNewOrder(0);
  // ts = 0 在 now = window_ns - 1 仍未过期，now = window_ns 恰好过期。
  EXPECT_EQ(throttler.order_count(kWindowNs - 1), 1u);
  EXPECT_EQ(throttler.order_count(kWindowNs), 0u);

  throttler.Reset();
  throttler.RecordNewOrder(1);
  // ts = 1 应在 now = 1 + window_ns 恰好过期（平移不变）。
  EXPECT_EQ(throttler.order_count(kWindowNs), 1u);
  EXPECT_EQ(throttler.order_count(1 + kWindowNs), 0u);

  throttler.Reset();
  throttler.RecordCancel(1);
  EXPECT_EQ(throttler.cancel_count(1 + kWindowNs), 0u);
}

TEST(CancelThrottlerTest, ZeroWindowNeverExpires) {
  CancelThrottlerConfig cfg;
  cfg.window_ns = 0;
  CancelRateThrottler throttler(cfg);

  throttler.RecordNewOrder(100);
  throttler.RecordCancel(100);
  EXPECT_EQ(throttler.order_count(std::numeric_limits<std::uint64_t>::max()),
            1u);
  EXPECT_EQ(throttler.cancel_count(1'000'000'000'000ULL), 1u);
  EXPECT_EQ(throttler.order_count(100), 1u);
}

TEST(CancelThrottlerTest, ShouldRepriceExtremePricesAndDegenerateConfig) {
  CancelRateThrottler throttler;
  constexpr trading::Price kMax = std::numeric_limits<trading::Price>::max();
  constexpr trading::Price kMin = std::numeric_limits<trading::Price>::min();
  // 精确 INT64_MAX 与 INT64_MIN 之间求差不应溢出。
  EXPECT_TRUE(throttler.ShouldReprice(kMax, kMin));
  EXPECT_TRUE(throttler.ShouldReprice(kMin, kMax));
  EXPECT_FALSE(throttler.ShouldReprice(kMax, kMax));
  EXPECT_FALSE(throttler.ShouldReprice(kMin, kMin));

  // min_reprice_ticks <= 0 时退化为仅判断价差非零。
  CancelThrottlerConfig non_positive_ticks;
  non_positive_ticks.min_reprice_ticks = 0;
  CancelRateThrottler zero_ticks(non_positive_ticks);
  EXPECT_FALSE(zero_ticks.ShouldReprice(10'000, 10'000));
  EXPECT_TRUE(zero_ticks.ShouldReprice(10'000, 10'001));

  non_positive_ticks.min_reprice_ticks = -3;
  CancelRateThrottler negative_ticks(non_positive_ticks);
  EXPECT_FALSE(negative_ticks.ShouldReprice(10'000, 10'000));
  EXPECT_TRUE(negative_ticks.ShouldReprice(10'000, 9'999));

  // tick_size < 0 同样退化为价差非零判定。
  CancelThrottlerConfig negative_tick_size;
  negative_tick_size.tick_size = -100;
  CancelRateThrottler negative_tick(negative_tick_size);
  EXPECT_FALSE(negative_tick.ShouldReprice(10'000, 10'000));
  EXPECT_TRUE(negative_tick.ShouldReprice(10'000, 10'001));
  EXPECT_TRUE(negative_tick.ShouldReprice(10'000, 9'999));
}

TEST(CancelThrottlerTest, CombinedCheckReturnsBlockRateLimit) {
  CancelThrottlerConfig cfg;
  cfg.max_cancels_per_window = 1;
  cfg.min_cancel_ratio_samples = 1'000;  // 隔离报撤比，仅触发笔数上限
  CancelRateThrottler throttler(cfg);
  const std::uint64_t now = 11'000;

  throttler.RecordCancel(now);
  EXPECT_EQ(throttler.CheckCancelOrReprice(10'000, 10'100, now),
            ThrottleDecision::kBlockRateLimit);
  EXPECT_EQ(throttler.CheckCancelOrReprice(10'000, 10'050, now),
            ThrottleDecision::kBlockHysteresis);
}

TEST(CancelThrottlerTest, ExemptCancelDoesNotPruneWindowCounters) {
  CancelRateThrottler throttler;
  const std::uint64_t now = 1'000;
  for (int i = 0; i < 3; ++i) {
    throttler.RecordNewOrder(now);
  }
  for (int i = 0; i < 2; ++i) {
    throttler.RecordCancel(now);
  }

  // 豁免撤单即使 now_ns = UINT64_MAX 也不得清理已有窗口计数。
  EXPECT_EQ(
      throttler.CheckCancel(std::numeric_limits<std::uint64_t>::max(),
                            CancelPriority::kKillSwitch),
      ThrottleDecision::kAllowExempt);

  // 原始窗口数据仍在，以原始时刻查询计数与比例保持一致。
  EXPECT_EQ(throttler.order_count(now), 3u);
  EXPECT_EQ(throttler.cancel_count(now), 2u);
  EXPECT_EQ(throttler.current_cancel_ratio_bps(now), 6'666u);
}

}  // namespace
