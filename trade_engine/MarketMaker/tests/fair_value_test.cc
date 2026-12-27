#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>

#include "mm/fair_value.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

using mm::BookLevel;
using mm::FairValueConfig;
using mm::FairValueEstimate;
using mm::FairValueEstimator;
using mm::TopOfBook;

constexpr std::uint64_t kMsNs = 1'000'000ULL;
constexpr std::uint64_t kSecNs = 1'000'000'000ULL;

TopOfBook MakeTop(double bid_price, double ask_price,
                  trading::Qty bid_qty = 100,
                  trading::Qty ask_qty = 100) {
  TopOfBook top;
  top.best_bid = BookLevel{trading::ToFixedPrice(bid_price), bid_qty, 1};
  top.best_ask = BookLevel{trading::ToFixedPrice(ask_price), ask_qty, 1};
  return top;
}

TEST(FairValueTest, MidAndMicroPriceWeights) {
  FairValueEstimator estimator;

  // Symmetric top of book: micro == mid.
  const auto symmetric = estimator.Update(MakeTop(10.00, 10.02, 100, 100), 0);
  ASSERT_TRUE(symmetric.valid);
  EXPECT_NEAR(symmetric.mid_price, 10.01, 1e-12);
  EXPECT_NEAR(symmetric.micro_price, 10.01, 1e-12);
  EXPECT_NEAR(symmetric.fair_value, 10.01, 1e-12);

  // Thick bid (bid_qty >> ask_qty): micro leans toward the ask.
  FairValueEstimator thick_bid;
  const auto lean_ask =
      thick_bid.Update(MakeTop(10.00, 10.02, 900, 100), 0);
  ASSERT_TRUE(lean_ask.valid);
  const double expected_ask = (10.00 * 100.0 + 10.02 * 900.0) / 1000.0;
  EXPECT_NEAR(lean_ask.micro_price, expected_ask, 1e-12);
  EXPECT_NEAR(lean_ask.micro_price, 10.018, 1e-12);
  EXPECT_GT(lean_ask.micro_price, lean_ask.mid_price);
  EXPECT_NEAR(lean_ask.fair_value, lean_ask.micro_price, 1e-12);

  // Thick ask (ask_qty >> bid_qty): micro leans toward the bid.
  FairValueEstimator thick_ask;
  const auto lean_bid =
      thick_ask.Update(MakeTop(10.00, 10.02, 100, 900), 0);
  ASSERT_TRUE(lean_bid.valid);
  const double expected_bid = (10.00 * 900.0 + 10.02 * 100.0) / 1000.0;
  EXPECT_NEAR(lean_bid.micro_price, expected_bid, 1e-12);
  EXPECT_NEAR(lean_bid.micro_price, 10.002, 1e-12);
  EXPECT_LT(lean_bid.micro_price, lean_bid.mid_price);

  // Zero quantities on both sides: micro falls back to mid.
  FairValueEstimator zero_qty;
  const auto fallback = zero_qty.Update(MakeTop(10.00, 10.02, 0, 0), 0);
  ASSERT_TRUE(fallback.valid);
  EXPECT_NEAR(fallback.micro_price, fallback.mid_price, 1e-12);
  EXPECT_NEAR(fallback.fair_value, fallback.mid_price, 1e-12);
}

TEST(FairValueTest, UnequalTickSpacingNormalizedVariance) {
  // 10 ms move of +0.1% vs 1000 ms move of +1% hold r^2 / dt roughly constant.
  FairValueEstimator fast;
  (void)fast.Update(MakeTop(99.99, 100.01), 0);
  const auto fast_ret =
      fast.Update(MakeTop(100.09, 100.11), 10 * kMsNs);
  ASSERT_TRUE(fast_ret.valid);
  ASSERT_EQ(fast_ret.sample_count, 1u);

  FairValueEstimator slow;
  (void)slow.Update(MakeTop(99.99, 100.01), 0);
  const auto slow_ret =
      slow.Update(MakeTop(100.99, 101.01), 1000 * kMsNs);
  ASSERT_TRUE(slow_ret.valid);
  ASSERT_EQ(slow_ret.sample_count, 1u);

  const double r_fast = std::log(1.001);
  const double r_slow = std::log(1.01);
  const double expected_fast = r_fast * r_fast / 0.01;
  const double expected_slow = r_slow * r_slow / 1.0;

  EXPECT_NEAR(fast.variance_per_sec(), expected_fast, 1e-12);
  EXPECT_NEAR(slow.variance_per_sec(), expected_slow, 1e-12);
  // Both are O(1e-4) in units of s^-1 despite different dt and move sizes.
  EXPECT_NEAR(fast.variance_per_sec(), slow.variance_per_sec(),
              0.02 * expected_fast);
  EXPECT_NEAR(fast_ret.sigma_per_sqrt_sec,
              std::sqrt(fast.variance_per_sec()), 1e-12);
}

TEST(FairValueTest, ColdStartWarmupGuard) {
  FairValueConfig cfg;
  cfg.warmup_samples = 3;
  FairValueEstimator estimator(cfg);

  // First valid tick initializes state without counting as a return.
  auto est = estimator.Update(MakeTop(10.00, 10.02), 0);
  ASSERT_TRUE(est.valid);
  EXPECT_EQ(est.sample_count, 0u);
  EXPECT_FALSE(est.warmed_up);
  EXPECT_FALSE(estimator.IsWarmedUp());
  EXPECT_DOUBLE_EQ(est.variance_per_sec, 0.0);

  double price = 10.00;
  for (std::size_t i = 1; i <= 3; ++i) {
    price += 0.01;
    est = estimator.Update(MakeTop(price, price + 0.02), i * kSecNs);
    EXPECT_EQ(est.sample_count, i);
    EXPECT_EQ(estimator.sample_count(), i);
    if (i < cfg.warmup_samples) {
      EXPECT_FALSE(est.warmed_up);
      EXPECT_FALSE(estimator.IsWarmedUp());
    } else {
      EXPECT_TRUE(est.warmed_up);
      EXPECT_TRUE(estimator.IsWarmedUp());
    }
  }
}

TEST(FairValueTest, ClampingAndInvalidBookRejection) {
  // max_step_var clamps an extreme single-tick jump.
  {
    FairValueConfig cfg;
    cfg.max_step_var = 0.01;
    FairValueEstimator estimator(cfg);
    (void)estimator.Update(MakeTop(9.99, 10.01), 0);
    const auto est = estimator.Update(MakeTop(19.99, 20.01), kSecNs);
    ASSERT_TRUE(est.valid);
    EXPECT_NEAR(est.variance_per_sec, 0.01, 1e-12);
  }

  // Tiny dt is clamped to dt_min_sec (1 ms).
  {
    FairValueEstimator estimator;
    (void)estimator.Update(MakeTop(99.99, 100.01), 0);
    const auto est = estimator.Update(MakeTop(100.09, 100.11), 1);
    ASSERT_TRUE(est.valid);
    const double r = std::log(1.001);
    EXPECT_NEAR(est.variance_per_sec, (r * r) / 0.001, 1e-12);
  }

  // Huge dt is clamped to dt_max_sec (10 s).
  {
    FairValueEstimator estimator;
    (void)estimator.Update(MakeTop(99.99, 100.01), 0);
    const auto est =
        estimator.Update(MakeTop(100.09, 100.11), 100 * kSecNs);
    ASSERT_TRUE(est.valid);
    const double r = std::log(1.001);
    EXPECT_NEAR(est.variance_per_sec, (r * r) / 10.0, 1e-12);
  }

  // Invalid/crossed/malformed books are rejected without corrupting state.
  {
    FairValueEstimator estimator;
    (void)estimator.Update(MakeTop(10.00, 10.02), 0);
    const auto good = estimator.Update(MakeTop(10.10, 10.12), kSecNs);
    ASSERT_TRUE(good.valid);
    ASSERT_EQ(good.sample_count, 1u);
    const double saved_var = good.variance_per_sec;
    ASSERT_GT(saved_var, 0.0);

    TopOfBook one_sided;
    one_sided.best_bid = BookLevel{trading::ToFixedPrice(10.10), 100, 1};

    TopOfBook crossed;
    crossed.best_bid = BookLevel{trading::ToFixedPrice(10.20), 100, 1};
    crossed.best_ask = BookLevel{trading::ToFixedPrice(10.10), 100, 1};

    TopOfBook zero_price;
    zero_price.best_bid = BookLevel{0, 100, 1};
    zero_price.best_ask = BookLevel{trading::ToFixedPrice(10.10), 100, 1};

    TopOfBook negative_qty;
    negative_qty.best_bid = BookLevel{trading::ToFixedPrice(10.00), -1, 1};
    negative_qty.best_ask = BookLevel{trading::ToFixedPrice(10.10), 100, 1};

    const TopOfBook bad_books[] = {one_sided, crossed, zero_price,
                                   negative_qty};
    std::uint64_t ts = 2 * kSecNs;
    for (const TopOfBook& bad : bad_books) {
      const auto rejected = estimator.Update(bad, ts);
      EXPECT_FALSE(rejected.valid);
      EXPECT_FALSE(rejected.warmed_up);
      EXPECT_EQ(rejected.sample_count, 1u);
      EXPECT_DOUBLE_EQ(rejected.variance_per_sec, saved_var);
      EXPECT_DOUBLE_EQ(estimator.variance_per_sec(), saved_var);
      EXPECT_EQ(estimator.sample_count(), 1u);
      ts += kSecNs;
    }

    // Next valid tick at t = 2 s uses last valid (price 10.10 @ 1 s):
    // same price means r == 0, confirming bad books did not advance state.
    const auto resumed = estimator.Update(MakeTop(10.10, 10.12), 2 * kSecNs);
    ASSERT_TRUE(resumed.valid);
    EXPECT_EQ(resumed.sample_count, 2u);
    EXPECT_NEAR(resumed.variance_per_sec, 0.9 * saved_var, 1e-12);
  }
}

TEST(FairValueTest, OutOfOrderAndDuplicateTimestampIgnored) {
  FairValueConfig cfg;
  cfg.warmup_samples = 1;
  cfg.ema_alpha = 0.1;
  FairValueEstimator estimator(cfg);

  (void)estimator.Update(MakeTop(10.00, 10.02), 0);
  const auto first = estimator.Update(MakeTop(10.10, 10.12), 10 * kMsNs);
  ASSERT_TRUE(first.valid);
  ASSERT_EQ(first.sample_count, 1u);
  const double saved_var = first.variance_per_sec;
  ASSERT_GT(saved_var, 0.0);

  // Duplicate timestamp (now == last_ts) with a distant price must not
  // update variance, sample_count, or overwrite last_ts/last_price.
  const auto duplicate =
      estimator.Update(MakeTop(11.00, 11.02), 10 * kMsNs);
  ASSERT_TRUE(duplicate.valid);
  EXPECT_EQ(duplicate.sample_count, 1u);
  EXPECT_DOUBLE_EQ(duplicate.variance_per_sec, saved_var);
  EXPECT_EQ(estimator.sample_count(), 1u);

  // Earlier timestamp is also ignored.
  const auto earlier = estimator.Update(MakeTop(9.00, 9.02), 5 * kMsNs);
  ASSERT_TRUE(earlier.valid);
  EXPECT_EQ(earlier.sample_count, 1u);
  EXPECT_DOUBLE_EQ(earlier.variance_per_sec, saved_var);

  // Next tick at 20 ms with the same price as at 10 ms yields r == 0, proving
  // last_price_ stayed paired with last_ts_ns_ (10 ms, 10.10).
  const auto next = estimator.Update(MakeTop(10.10, 10.12), 20 * kMsNs);
  ASSERT_TRUE(next.valid);
  EXPECT_EQ(next.sample_count, 2u);
  EXPECT_NEAR(next.variance_per_sec, (1.0 - cfg.ema_alpha) * saved_var,
              1e-12);
}

TEST(FairValueTest, ResetRestoresInitialState) {
  FairValueConfig cfg;
  cfg.warmup_samples = 2;
  FairValueEstimator estimator(cfg);

  (void)estimator.Update(MakeTop(10.00, 10.02), 0);
  (void)estimator.Update(MakeTop(10.10, 10.12), kSecNs);
  (void)estimator.Update(MakeTop(10.20, 10.22), 2 * kSecNs);
  ASSERT_TRUE(estimator.IsWarmedUp());
  ASSERT_GT(estimator.variance_per_sec(), 0.0);

  estimator.Reset();
  EXPECT_EQ(estimator.sample_count(), 0u);
  EXPECT_DOUBLE_EQ(estimator.variance_per_sec(), 0.0);
  EXPECT_DOUBLE_EQ(estimator.sigma_per_sqrt_sec(), 0.0);
  EXPECT_FALSE(estimator.IsWarmedUp());
  EXPECT_EQ(estimator.config().warmup_samples, 2u);

  // Next tick re-initializes without producing a return.
  const auto reinit = estimator.Update(MakeTop(50.00, 50.02), kSecNs);
  ASSERT_TRUE(reinit.valid);
  EXPECT_EQ(reinit.sample_count, 0u);
  EXPECT_DOUBLE_EQ(reinit.variance_per_sec, 0.0);
  EXPECT_FALSE(reinit.warmed_up);

  const auto first_ret =
      estimator.Update(MakeTop(50.50, 50.52), 2 * kSecNs);
  ASSERT_TRUE(first_ret.valid);
  EXPECT_EQ(first_ret.sample_count, 1u);
  const double r = std::log(50.51 / 50.01);
  EXPECT_NEAR(first_ret.variance_per_sec, r * r, 1e-12);
  EXPECT_FALSE(first_ret.warmed_up);

  const auto second_ret =
      estimator.Update(MakeTop(50.50, 50.52), 3 * kSecNs);
  ASSERT_TRUE(second_ret.valid);
  EXPECT_EQ(second_ret.sample_count, 2u);
  EXPECT_TRUE(second_ret.warmed_up);
}

TEST(FairValueTest, UseMidPriceSelectsMidAsFairValue) {
  FairValueConfig cfg;
  cfg.use_micro_price = false;
  FairValueEstimator estimator(cfg);

  const auto est = estimator.Update(MakeTop(10.00, 10.02, 900, 100), 0);
  ASSERT_TRUE(est.valid);
  EXPECT_NEAR(est.mid_price, 10.01, 1e-12);
  EXPECT_NEAR(est.micro_price, 10.018, 1e-12);
  EXPECT_NEAR(est.fair_value, est.mid_price, 1e-12);
  EXPECT_NE(est.fair_value, est.micro_price);
}

TEST(FairValueTest, ConfigValuesAreSanitized) {
  FairValueConfig cfg;
  cfg.ema_alpha = 2.0;
  cfg.dt_min_sec = -1.0;
  cfg.dt_max_sec = -5.0;
  cfg.max_step_var = 0.0;
  FairValueEstimator estimator(cfg);

  const FairValueConfig& sanitized = estimator.config();
  EXPECT_GT(sanitized.ema_alpha, 0.0);
  EXPECT_LE(sanitized.ema_alpha, 1.0);
  EXPECT_DOUBLE_EQ(sanitized.ema_alpha, 1.0);
  EXPECT_GT(sanitized.dt_min_sec, 0.0);
  EXPECT_GE(sanitized.dt_max_sec, sanitized.dt_min_sec);
  EXPECT_GT(sanitized.max_step_var, 0.0);
}

}  // namespace
