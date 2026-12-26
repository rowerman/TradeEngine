#include <gtest/gtest.h>

#include <cstddef>
#include <limits>
#include <string>

#include "algo/risk_guard.h"

namespace {

using algo::Price;
using algo::RiskConfig;
using algo::RiskDecision;
using algo::RiskGuard;
using algo::RiskTripReason;
using algo::TimestampMs;

RiskConfig DisabledConfig() {
  RiskConfig config;
  config.max_consecutive_rejects = 0;
  config.min_orders_for_cancel_ratio = 10;
  config.max_cancel_ratio = 0.0;
  config.max_price_deviation_bps = 0.0;
  config.reject_backoff_ms = 0;
  return config;
}

RiskConfig RejectConfig(std::size_t limit = 3, TimestampMs backoff = 1000) {
  RiskConfig config = DisabledConfig();
  config.max_consecutive_rejects = limit;
  config.reject_backoff_ms = backoff;
  return config;
}

RiskConfig CancelConfig(std::size_t min_orders = 10, double ratio = 0.8) {
  RiskConfig config = DisabledConfig();
  config.min_orders_for_cancel_ratio = min_orders;
  config.max_cancel_ratio = ratio;
  return config;
}

RiskConfig DeviationConfig(double max_bps = 500.0) {
  RiskConfig config = DisabledConfig();
  config.max_price_deviation_bps = max_bps;
  return config;
}

void ExpectBlocked(const RiskDecision& decision, bool should_pause,
                   RiskTripReason reason, TimestampMs retry_after_ms = 0) {
  EXPECT_FALSE(decision.allowed);
  EXPECT_EQ(decision.should_pause, should_pause);
  EXPECT_EQ(decision.reason, reason);
  EXPECT_EQ(decision.retry_after_ms, retry_after_ms);
}

void ExpectAllowed(const RiskDecision& decision) {
  EXPECT_TRUE(decision.allowed);
  EXPECT_FALSE(decision.should_pause);
  EXPECT_EQ(decision.reason, RiskTripReason::kNone);
  EXPECT_EQ(decision.retry_after_ms, 0);
}

TEST(RiskGuardTest, ValidateConfigAcceptsAndRejects) {
  std::string error = "sentinel";
  EXPECT_TRUE(RiskGuard::ValidateConfig(RiskConfig{}, &error));
  EXPECT_TRUE(error.empty());
  EXPECT_TRUE(RiskGuard::ValidateConfig(RiskConfig{}, nullptr));
  EXPECT_TRUE(RiskGuard::ValidateConfig(DisabledConfig()));

  RiskConfig verified = DisabledConfig();
  verified.max_cancel_ratio = 0.0;
  EXPECT_TRUE(RiskGuard::ValidateConfig(verified));
  verified.max_cancel_ratio = 1.0;
  EXPECT_TRUE(RiskGuard::ValidateConfig(verified));
  verified.max_cancel_ratio = 0.5;
  verified.max_price_deviation_bps = 1e9;
  verified.reject_backoff_ms = std::numeric_limits<TimestampMs>::max();
  EXPECT_TRUE(RiskGuard::ValidateConfig(verified));
  verified.max_price_deviation_bps = 0.0;
  verified.reject_backoff_ms = 0;
  EXPECT_TRUE(RiskGuard::ValidateConfig(verified));

  auto expect_invalid = [](const RiskConfig& config) {
    std::string err = "sentinel";
    EXPECT_FALSE(RiskGuard::ValidateConfig(config, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err, "sentinel");
    EXPECT_FALSE(RiskGuard::ValidateConfig(config));
    EXPECT_FALSE(RiskGuard::ValidateConfig(config, nullptr));
  };

  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();

  RiskConfig bad = RiskConfig{};
  bad.max_cancel_ratio = nan;
  expect_invalid(bad);
  bad = RiskConfig{};
  bad.max_cancel_ratio = inf;
  expect_invalid(bad);
  bad = RiskConfig{};
  bad.max_cancel_ratio = -inf;
  expect_invalid(bad);
  bad = RiskConfig{};
  bad.max_cancel_ratio = -0.01;
  expect_invalid(bad);
  bad = RiskConfig{};
  bad.max_cancel_ratio = 1.01;
  expect_invalid(bad);

  bad = RiskConfig{};
  bad.max_price_deviation_bps = nan;
  expect_invalid(bad);
  bad = RiskConfig{};
  bad.max_price_deviation_bps = inf;
  expect_invalid(bad);
  bad = RiskConfig{};
  bad.max_price_deviation_bps = -inf;
  expect_invalid(bad);
  bad = RiskConfig{};
  bad.max_price_deviation_bps = -0.01;
  expect_invalid(bad);

  bad = RiskConfig{};
  bad.reject_backoff_ms = -1;
  expect_invalid(bad);
  bad = RiskConfig{};
  bad.reject_backoff_ms = std::numeric_limits<TimestampMs>::min();
  expect_invalid(bad);

  // Multiple invalid fields still fail.
  bad = RiskConfig{};
  bad.max_cancel_ratio = 1.5;
  bad.max_price_deviation_bps = -1.0;
  bad.reject_backoff_ms = -5;
  expect_invalid(bad);
}

TEST(RiskGuardTest, DefaultsAndGetters) {
  RiskGuard guard;
  EXPECT_TRUE(guard.IsValid());
  EXPECT_EQ(guard.Config().max_consecutive_rejects, 3U);
  EXPECT_EQ(guard.Config().min_orders_for_cancel_ratio, 10U);
  EXPECT_DOUBLE_EQ(guard.Config().max_cancel_ratio, 0.8);
  EXPECT_DOUBLE_EQ(guard.Config().max_price_deviation_bps, 500.0);
  EXPECT_EQ(guard.Config().reject_backoff_ms, 1000);

  EXPECT_TRUE(guard.IsConnected());
  EXPECT_FALSE(guard.IsTripped());
  EXPECT_EQ(guard.LastTripReason(), RiskTripReason::kNone);
  EXPECT_EQ(guard.ConsecutiveRejects(), 0U);
  EXPECT_EQ(guard.TotalOrders(), 0U);
  EXPECT_EQ(guard.CanceledOrders(), 0U);
  EXPECT_DOUBLE_EQ(guard.CancelRatio(), 0.0);
  EXPECT_EQ(guard.BackoffUntilMs(), 0);

  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 0));

  guard.OnNewOrderSubmitted();
  guard.OnNewOrderSubmitted();
  guard.OnOrderCanceled();
  EXPECT_EQ(guard.TotalOrders(), 2U);
  EXPECT_EQ(guard.CanceledOrders(), 1U);
  EXPECT_DOUBLE_EQ(guard.CancelRatio(), 0.5);
}

TEST(RiskGuardTest, InvalidConfigFailsClosed) {
  RiskConfig config;
  config.max_cancel_ratio = std::numeric_limits<double>::quiet_NaN();
  RiskGuard guard(config);
  EXPECT_FALSE(guard.IsValid());

  for (int i = 0; i < 5; ++i) {
    ExpectBlocked(guard.CheckNewOrder(10000, 10000, i * 1000), true,
                  RiskTripReason::kNone);
    EXPECT_FALSE(guard.IsTripped());
  }
  guard.Reset();
  EXPECT_FALSE(guard.IsValid());
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 10000), true,
                RiskTripReason::kNone);
}

TEST(RiskGuardTest, DisconnectedTripsAndLatchesAcrossReconnect) {
  RiskGuard guard;
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 0));

  guard.OnConnectionState(false);
  EXPECT_FALSE(guard.IsConnected());

  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 100), true,
                RiskTripReason::kDisconnected);
  EXPECT_TRUE(guard.IsTripped());
  EXPECT_EQ(guard.LastTripReason(), RiskTripReason::kDisconnected);

  // Reconnect alone must not bypass the latched trip.
  guard.OnConnectionState(true);
  EXPECT_TRUE(guard.IsConnected());
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 200), true,
                RiskTripReason::kDisconnected);
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 300), true,
                RiskTripReason::kDisconnected);

  // Reset clears the latch while connection is now healthy.
  guard.Reset();
  EXPECT_FALSE(guard.IsTripped());
  EXPECT_EQ(guard.LastTripReason(), RiskTripReason::kNone);
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 400));
}

TEST(RiskGuardTest, ConsecutiveRejectBackoffBeforeThreshold) {
  RiskGuard guard(RejectConfig(3, 1000));

  guard.OnOrderRejected(1000);
  EXPECT_EQ(guard.ConsecutiveRejects(), 1U);
  EXPECT_EQ(guard.BackoffUntilMs(), 2000);

  // Strictly inside the cooldown: blocked without pausing, retry deadline set.
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 1000), false,
                RiskTripReason::kNone, 2000);
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 1999), false,
                RiskTripReason::kNone, 2000);
  EXPECT_FALSE(guard.IsTripped());

  // Deadline reached: allowed again.
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 2000));
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 5000));

  // A second reject re-arms the cooldown.
  guard.OnOrderRejected(2500);
  EXPECT_EQ(guard.ConsecutiveRejects(), 2U);
  EXPECT_EQ(guard.BackoffUntilMs(), 3500);
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 3000), false,
                RiskTripReason::kNone, 3500);
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 3500));

  // reject_backoff_ms == 0 disables the cooldown entirely.
  RiskGuard no_backoff(RejectConfig(3, 0));
  no_backoff.OnOrderRejected(1000);
  EXPECT_EQ(no_backoff.ConsecutiveRejects(), 1U);
  EXPECT_EQ(no_backoff.BackoffUntilMs(), 1000);
  ExpectAllowed(no_backoff.CheckNewOrder(10000, 10000, 1000));
}

TEST(RiskGuardTest, RejectBackoffOverflowSaturates) {
  constexpr TimestampMs kMax = std::numeric_limits<TimestampMs>::max();
  RiskGuard guard(RejectConfig(3, 1000));

  guard.OnOrderRejected(kMax - 5);
  EXPECT_EQ(guard.BackoffUntilMs(), kMax);
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, kMax - 1), false,
                RiskTripReason::kNone, kMax);
  // now_ms == backoff_until_ms ends the cooldown.
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, kMax));

  guard.OnOrderRejected(kMax);
  EXPECT_EQ(guard.BackoffUntilMs(), kMax);
}

TEST(RiskGuardTest, AcceptedResetsRejectStreakAndBackoff) {
  RiskGuard guard(RejectConfig(3, 1000));

  guard.OnOrderRejected(1000);
  guard.OnOrderRejected(1500);
  EXPECT_EQ(guard.ConsecutiveRejects(), 2U);
  EXPECT_EQ(guard.BackoffUntilMs(), 2500);
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 2000), false,
                RiskTripReason::kNone, 2500);

  guard.OnOrderAccepted();
  EXPECT_EQ(guard.ConsecutiveRejects(), 0U);
  EXPECT_EQ(guard.BackoffUntilMs(), 0);
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 2000));

  // Streak restarts from zero after acceptance.
  guard.OnOrderRejected(3000);
  guard.OnOrderRejected(4000);
  EXPECT_EQ(guard.ConsecutiveRejects(), 2U);
  EXPECT_FALSE(guard.IsTripped());
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 4500), false,
                RiskTripReason::kNone, 5000);
}

TEST(RiskGuardTest, ConsecutiveRejectThresholdTrips) {
  RiskGuard guard(RejectConfig(3, 1000));

  guard.OnOrderRejected(1000);
  guard.OnOrderRejected(2000);
  EXPECT_FALSE(guard.IsTripped());
  guard.OnOrderRejected(2500);
  EXPECT_EQ(guard.ConsecutiveRejects(), 3U);

  // Threshold reached even while still inside the backoff window.
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 2500), true,
                RiskTripReason::kConsecutiveRejects);
  EXPECT_TRUE(guard.IsTripped());
  EXPECT_EQ(guard.LastTripReason(), RiskTripReason::kConsecutiveRejects);

  // Latched even after cooldown and even if a streak reset callback arrives.
  guard.OnOrderAccepted();
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 99999), true,
                RiskTripReason::kConsecutiveRejects);
}

TEST(RiskGuardTest, MaxConsecutiveRejectsZeroDisablesRuleAndBackoff) {
  RiskGuard guard(RejectConfig(0, 1000));
  EXPECT_TRUE(guard.IsValid());

  for (int i = 0; i < 5; ++i) {
    guard.OnOrderRejected(1000);
  }
  EXPECT_EQ(guard.ConsecutiveRejects(), 5U);
  EXPECT_EQ(guard.BackoffUntilMs(), 2000);
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 1500));
  EXPECT_FALSE(guard.IsTripped());
}

TEST(RiskGuardTest, CancelRatioBelowMinOrdersAllowed) {
  RiskGuard guard(CancelConfig(10, 0.8));

  for (int i = 0; i < 9; ++i) {
    guard.OnNewOrderSubmitted();
    guard.OnOrderCanceled();
  }
  EXPECT_EQ(guard.TotalOrders(), 9U);
  EXPECT_EQ(guard.CanceledOrders(), 9U);
  EXPECT_DOUBLE_EQ(guard.CancelRatio(), 1.0);
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 0));
  EXPECT_FALSE(guard.IsTripped());
}

TEST(RiskGuardTest, CancelRatioThresholdStrictlyAbove) {
  RiskGuard at_limit(CancelConfig(10, 0.8));
  for (int i = 0; i < 10; ++i) {
    at_limit.OnNewOrderSubmitted();
  }
  for (int i = 0; i < 8; ++i) {
    at_limit.OnOrderCanceled();
  }
  EXPECT_DOUBLE_EQ(at_limit.CancelRatio(), 0.8);
  ExpectAllowed(at_limit.CheckNewOrder(10000, 10000, 0));

  // Strictly above the ratio trips.
  at_limit.OnOrderCanceled();
  EXPECT_DOUBLE_EQ(at_limit.CancelRatio(), 0.9);
  ExpectBlocked(at_limit.CheckNewOrder(10000, 10000, 0), true,
                RiskTripReason::kCancelRatioExceeded);
  EXPECT_TRUE(at_limit.IsTripped());
  EXPECT_EQ(at_limit.LastTripReason(),
            RiskTripReason::kCancelRatioExceeded);
}

TEST(RiskGuardTest, CancelRatioMinOrdersZeroArmsAtOne) {
  RiskGuard guard(CancelConfig(0, 0.8));
  // No orders yet: ratio check not armed.
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 0));

  guard.OnNewOrderSubmitted();
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 0));
  guard.OnOrderCanceled();
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 0), true,
                RiskTripReason::kCancelRatioExceeded);
}

TEST(RiskGuardTest, CancelRatioDisabledOrOneNeverTrips) {
  RiskGuard disabled(CancelConfig(0, 0.0));
  for (int i = 0; i < 20; ++i) {
    disabled.OnNewOrderSubmitted();
    disabled.OnOrderCanceled();
  }
  EXPECT_DOUBLE_EQ(disabled.CancelRatio(), 1.0);
  ExpectAllowed(disabled.CheckNewOrder(10000, 10000, 0));
  EXPECT_FALSE(disabled.IsTripped());

  RiskGuard all_canceled(CancelConfig(10, 1.0));
  for (int i = 0; i < 10; ++i) {
    all_canceled.OnNewOrderSubmitted();
    all_canceled.OnOrderCanceled();
  }
  EXPECT_DOUBLE_EQ(all_canceled.CancelRatio(), 1.0);
  ExpectAllowed(all_canceled.CheckNewOrder(10000, 10000, 0));
  EXPECT_FALSE(all_canceled.IsTripped());
}

TEST(RiskGuardTest, PriceDeviationBoundariesUpsideAndDownside) {
  RiskGuard within(DeviationConfig(500.0));
  ExpectAllowed(within.CheckNewOrder(10500, 10000, 0));
  ExpectAllowed(within.CheckNewOrder(10499, 10000, 0));
  ExpectAllowed(within.CheckNewOrder(10000, 10000, 0));
  ExpectAllowed(within.CheckNewOrder(9500, 10000, 0));
  ExpectAllowed(within.CheckNewOrder(9501, 10000, 0));
  EXPECT_FALSE(within.IsTripped());

  RiskGuard upside(DeviationConfig(500.0));
  ExpectBlocked(upside.CheckNewOrder(10501, 10000, 0), true,
                RiskTripReason::kPriceDeviationExceeded);
  EXPECT_TRUE(upside.IsTripped());

  RiskGuard downside(DeviationConfig(500.0));
  ExpectBlocked(downside.CheckNewOrder(9499, 10000, 0), true,
                RiskTripReason::kPriceDeviationExceeded);
  EXPECT_TRUE(downside.IsTripped());

  // Exact boundary just outside on the downside trips as well.
  RiskGuard downside_edge(DeviationConfig(500.0));
  ExpectBlocked(downside_edge.CheckNewOrder(9498, 10000, 0), true,
                RiskTripReason::kPriceDeviationExceeded);
}

TEST(RiskGuardTest, PriceDeviationDisabledAndNonPositivePricesSkipped) {
  RiskGuard disabled(DeviationConfig(0.0));
  ExpectAllowed(disabled.CheckNewOrder(1000000, 1, 0));
  ExpectAllowed(disabled.CheckNewOrder(-100, 10000, 0));
  EXPECT_FALSE(disabled.IsTripped());

  RiskGuard guard(DeviationConfig(500.0));
  // Skipped safely when either price is non-positive.
  ExpectAllowed(guard.CheckNewOrder(0, 10000, 0));
  ExpectAllowed(guard.CheckNewOrder(-100, 10000, 0));
  ExpectAllowed(guard.CheckNewOrder(10000, 0, 0));
  ExpectAllowed(guard.CheckNewOrder(10000, -1, 0));
  ExpectAllowed(guard.CheckNewOrder(0, 0, 0));
  EXPECT_FALSE(guard.IsTripped());
}

TEST(RiskGuardTest, PriceDeviationLargeValuesOverflowSafe) {
  constexpr Price kMax = std::numeric_limits<Price>::max();
  constexpr Price kMin = std::numeric_limits<Price>::min();

  RiskGuard equal(DeviationConfig(500.0));
  ExpectAllowed(equal.CheckNewOrder(kMax, kMax, 0));

  RiskGuard half(DeviationConfig(500.0));
  ExpectBlocked(half.CheckNewOrder(kMax / 2, kMax, 0), true,
                RiskTripReason::kPriceDeviationExceeded);

  RiskGuard tiny_ref(DeviationConfig(500.0));
  ExpectBlocked(tiny_ref.CheckNewOrder(kMax, 1, 0), true,
                RiskTripReason::kPriceDeviationExceeded);

  RiskGuard reverse_tiny(DeviationConfig(500.0));
  ExpectBlocked(reverse_tiny.CheckNewOrder(1, kMax, 0), true,
                RiskTripReason::kPriceDeviationExceeded);

  // Extreme positive with a non-positive reference is skipped.
  RiskGuard non_positive_ref(DeviationConfig(500.0));
  ExpectAllowed(non_positive_ref.CheckNewOrder(kMax, 0, 0));
  ExpectAllowed(non_positive_ref.CheckNewOrder(kMax, kMin, 0));
  ExpectAllowed(non_positive_ref.CheckNewOrder(kMin, kMax, 0));

  // Very large but finite tolerance still permits the extreme ratio.
  RiskGuard huge_budget(DeviationConfig(1e30));
  ExpectAllowed(huge_budget.CheckNewOrder(kMax, 1, 0));
}

TEST(RiskGuardTest, PriorityOrderAcrossAllRules) {
  RiskConfig all_enabled;
  all_enabled.max_consecutive_rejects = 2;
  all_enabled.min_orders_for_cancel_ratio = 2;
  all_enabled.max_cancel_ratio = 0.5;
  all_enabled.max_price_deviation_bps = 100.0;
  all_enabled.reject_backoff_ms = 1000;

  // 1. Disconnected beats rejects, cancel ratio and price deviation.
  {
    RiskGuard guard(all_enabled);
    guard.OnNewOrderSubmitted();
    guard.OnNewOrderSubmitted();
    guard.OnOrderCanceled();
    guard.OnOrderCanceled();
    guard.OnOrderRejected(0);
    guard.OnOrderRejected(10);
    guard.OnConnectionState(false);
    ExpectBlocked(guard.CheckNewOrder(20000, 10000, 500), true,
                  RiskTripReason::kDisconnected);
  }

  // 2. Consecutive rejects beat cancel ratio and price deviation.
  {
    RiskGuard guard(all_enabled);
    guard.OnNewOrderSubmitted();
    guard.OnNewOrderSubmitted();
    guard.OnOrderCanceled();
    guard.OnOrderCanceled();
    guard.OnOrderRejected(0);
    guard.OnOrderRejected(10);
    ExpectBlocked(guard.CheckNewOrder(20000, 10000, 500), true,
                  RiskTripReason::kConsecutiveRejects);
  }

  // 3. Cancel ratio beats price deviation and reject backoff.
  {
    RiskGuard guard(all_enabled);
    guard.OnNewOrderSubmitted();
    guard.OnNewOrderSubmitted();
    guard.OnOrderCanceled();
    guard.OnOrderCanceled();
    guard.OnOrderRejected(0);
    ExpectBlocked(guard.CheckNewOrder(20000, 10000, 500), true,
                  RiskTripReason::kCancelRatioExceeded);
  }

  // 4. Price deviation beats reject backoff.
  {
    RiskGuard guard(all_enabled);
    guard.OnNewOrderSubmitted();
    guard.OnNewOrderSubmitted();
    guard.OnOrderCanceled();
    guard.OnOrderRejected(0);
    ExpectBlocked(guard.CheckNewOrder(20000, 10000, 500), true,
                  RiskTripReason::kPriceDeviationExceeded);
  }

  // 5. With all trip rules passing, reject backoff blocks without pausing.
  {
    RiskGuard guard(all_enabled);
    guard.OnNewOrderSubmitted();
    guard.OnNewOrderSubmitted();
    guard.OnOrderCanceled();
    guard.OnOrderRejected(1000);
    ExpectBlocked(guard.CheckNewOrder(10000, 10000, 1500), false,
                  RiskTripReason::kNone, 2000);
    ExpectAllowed(guard.CheckNewOrder(10000, 10000, 2000));
  }
}

TEST(RiskGuardTest, ResetClearsLatchCountersBackoffPreservesConnection) {
  RiskGuard guard(RejectConfig(3, 1000));

  for (int i = 0; i < 4; ++i) {
    guard.OnNewOrderSubmitted();
  }
  guard.OnOrderCanceled();
  guard.OnOrderRejected(1000);
  EXPECT_EQ(guard.ConsecutiveRejects(), 1U);
  EXPECT_EQ(guard.BackoffUntilMs(), 2000);

  guard.OnConnectionState(false);
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 1500), true,
                RiskTripReason::kDisconnected);
  EXPECT_TRUE(guard.IsTripped());

  guard.Reset();
  EXPECT_FALSE(guard.IsTripped());
  EXPECT_EQ(guard.LastTripReason(), RiskTripReason::kNone);
  EXPECT_EQ(guard.ConsecutiveRejects(), 0U);
  EXPECT_EQ(guard.TotalOrders(), 0U);
  EXPECT_EQ(guard.CanceledOrders(), 0U);
  EXPECT_DOUBLE_EQ(guard.CancelRatio(), 0.0);
  EXPECT_EQ(guard.BackoffUntilMs(), 0);
  // Connection state is preserved, so a still-disconnected guard stays closed.
  EXPECT_FALSE(guard.IsConnected());
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 1600), true,
                RiskTripReason::kDisconnected);

  guard.OnConnectionState(true);
  guard.Reset();
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 1700));
}

TEST(RiskGuardTest, TrippedLatchNeverLeaksNewOrders) {
  RiskGuard guard(DeviationConfig(500.0));
  ExpectBlocked(guard.CheckNewOrder(20000, 10000, 0), true,
                RiskTripReason::kPriceDeviationExceeded);
  ASSERT_TRUE(guard.IsTripped());

  for (int i = 0; i < 100; ++i) {
    const RiskDecision decision =
        guard.CheckNewOrder(10000, 10000, static_cast<TimestampMs>(i) * 1000);
    ExpectBlocked(decision, true, RiskTripReason::kPriceDeviationExceeded);
  }
  EXPECT_EQ(guard.TotalOrders(), 0U);
  EXPECT_EQ(guard.CanceledOrders(), 0U);
  EXPECT_EQ(guard.ConsecutiveRejects(), 0U);
}

TEST(RiskGuardTest, CancelRatioExactBinary64Boundaries) {
  struct Case {
    double max_ratio;
    int allowed_canceled;
    int tripping_canceled;
  };
  const Case cases[] = {
      {0.3, 3, 4},
      {0.6, 6, 7},
      {0.7, 7, 8},
  };
  for (const Case& c : cases) {
    RiskGuard at_limit(CancelConfig(10, c.max_ratio));
    for (int i = 0; i < 10; ++i) {
      at_limit.OnNewOrderSubmitted();
    }
    for (int i = 0; i < c.allowed_canceled; ++i) {
      at_limit.OnOrderCanceled();
    }
    EXPECT_EQ(at_limit.CancelRatio(),
              static_cast<double>(c.allowed_canceled) / 10.0);
    ExpectAllowed(at_limit.CheckNewOrder(10000, 10000, 0));
    EXPECT_FALSE(at_limit.IsTripped());

    RiskGuard above(CancelConfig(10, c.max_ratio));
    for (int i = 0; i < 10; ++i) {
      above.OnNewOrderSubmitted();
    }
    for (int i = 0; i < c.tripping_canceled; ++i) {
      above.OnOrderCanceled();
    }
    ExpectBlocked(above.CheckNewOrder(10000, 10000, 0), true,
                  RiskTripReason::kCancelRatioExceeded);
    EXPECT_TRUE(above.IsTripped());
  }
}

TEST(RiskGuardTest, CanceledOrdersExceedingTotalOrders) {
  // Unarmed when no orders have been submitted.
  RiskGuard unarmed(CancelConfig(10, 0.8));
  for (int i = 0; i < 5; ++i) {
    unarmed.OnOrderCanceled();
  }
  EXPECT_EQ(unarmed.TotalOrders(), 0U);
  EXPECT_EQ(unarmed.CanceledOrders(), 5U);
  EXPECT_DOUBLE_EQ(unarmed.CancelRatio(), 0.0);
  ExpectAllowed(unarmed.CheckNewOrder(10000, 10000, 0));

  RiskGuard unarmed_min_zero(CancelConfig(0, 0.8));
  for (int i = 0; i < 3; ++i) {
    unarmed_min_zero.OnOrderCanceled();
  }
  ExpectAllowed(unarmed_min_zero.CheckNewOrder(10000, 10000, 0));

  // Armed with canceled > total: ratio 1.1 exceeds 1.0.
  RiskGuard armed(CancelConfig(10, 1.0));
  for (int i = 0; i < 10; ++i) {
    armed.OnNewOrderSubmitted();
  }
  for (int i = 0; i < 11; ++i) {
    armed.OnOrderCanceled();
  }
  EXPECT_DOUBLE_EQ(armed.CancelRatio(), 1.1);
  ExpectBlocked(armed.CheckNewOrder(10000, 10000, 0), true,
                RiskTripReason::kCancelRatioExceeded);
}

TEST(RiskGuardTest, TransientDisconnectReconnectDoesNotTrip) {
  RiskGuard guard;
  guard.OnConnectionState(false);
  guard.OnConnectionState(true);
  ExpectAllowed(guard.CheckNewOrder(10000, 10000, 0));
  EXPECT_FALSE(guard.IsTripped());
  EXPECT_EQ(guard.LastTripReason(), RiskTripReason::kNone);
}

TEST(RiskGuardTest, NegativeNowMsAndInvalidConfigBackoff) {
  constexpr TimestampMs kMin = std::numeric_limits<TimestampMs>::min();

  // now_ms == -reject_backoff_ms gives a zero deadline; cooldown must still be
  // detectable via allowed == false && should_pause == false.
  RiskGuard zero_deadline(RejectConfig(3, 1000));
  zero_deadline.OnOrderRejected(-1000);
  EXPECT_EQ(zero_deadline.BackoffUntilMs(), 0);
  ExpectBlocked(zero_deadline.CheckNewOrder(10000, 10000, -500), false,
                RiskTripReason::kNone, 0);
  ExpectAllowed(zero_deadline.CheckNewOrder(10000, 10000, 0));

  // Negative deadline from INT64_MIN now_ms does not overflow.
  RiskGuard negative_deadline(RejectConfig(3, 1000));
  negative_deadline.OnOrderRejected(kMin);
  EXPECT_EQ(negative_deadline.BackoffUntilMs(), kMin + 1000);
  ExpectBlocked(negative_deadline.CheckNewOrder(10000, 10000, kMin), false,
                RiskTripReason::kNone, kMin + 1000);
  ExpectAllowed(negative_deadline.CheckNewOrder(10000, 10000, 0));

  // Reject at 0 checked at INT64_MIN is inside cooldown.
  RiskGuard early_check(RejectConfig(3, 1000));
  early_check.OnOrderRejected(0);
  ExpectBlocked(early_check.CheckNewOrder(10000, 10000, kMin), false,
                RiskTripReason::kNone, 1000);

  // Invalid config with reject_backoff_ms == INT64_MIN still records backoff
  // safely without overflow.
  RiskGuard invalid_backoff(RejectConfig(3, kMin));
  EXPECT_FALSE(invalid_backoff.IsValid());
  invalid_backoff.OnOrderRejected(kMin);
  EXPECT_EQ(invalid_backoff.BackoffUntilMs(), kMin);
  invalid_backoff.OnOrderRejected(0);
  EXPECT_EQ(invalid_backoff.BackoffUntilMs(), kMin);
  invalid_backoff.OnOrderRejected(1000);
  EXPECT_EQ(invalid_backoff.BackoffUntilMs(), kMin + 1000);
  ExpectBlocked(invalid_backoff.CheckNewOrder(10000, 10000, 0), true,
                RiskTripReason::kNone);
}

TEST(RiskGuardTest, SingleRejectThresholdTripsImmediately) {
  RiskGuard guard(RejectConfig(1, 1000));
  guard.OnOrderRejected(1000);
  EXPECT_EQ(guard.ConsecutiveRejects(), 1U);
  EXPECT_EQ(guard.BackoffUntilMs(), 2000);
  // Threshold takes precedence over the reject cooldown: latched trip, not a
  // non-pausing backoff block.
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 1000), true,
                RiskTripReason::kConsecutiveRejects);
  EXPECT_TRUE(guard.IsTripped());
  ExpectBlocked(guard.CheckNewOrder(10000, 10000, 2000), true,
                RiskTripReason::kConsecutiveRejects);
}

}  // namespace
