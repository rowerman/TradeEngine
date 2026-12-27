#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <vector>

#include "mm/as_pricer.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

using mm::AsPricerConfig;
using mm::AsQuoteOutput;
using mm::AvellanedaStoikovPricer;
using mm::CeilPriceToTick;
using mm::FloorPriceToTick;

constexpr double kBaselineHalfSpreadBps = 6.664445432;  // log1p(1/1500) * 1e4

bool IsFinitePositive(double value) {
  return std::isfinite(value) && value > 0.0;
}

void ExpectWellFormed(AsQuoteOutput quote, trading::Price tick) {
  ASSERT_TRUE(quote.valid);
  ASSERT_TRUE(std::isfinite(quote.reservation_price));
  ASSERT_TRUE(std::isfinite(quote.half_spread_rel));
  ASSERT_TRUE(std::isfinite(quote.half_spread_bps));
  ASSERT_TRUE(IsFinitePositive(quote.raw_bid));
  ASSERT_TRUE(IsFinitePositive(quote.raw_ask));
  EXPECT_LE(quote.raw_bid, quote.raw_ask);
  EXPECT_GT(quote.bid_price, 0);
  EXPECT_GE(quote.bid_price, tick);
  EXPECT_GT(quote.ask_price, quote.bid_price);
  EXPECT_GE(quote.ask_price, quote.bid_price + tick);
  EXPECT_EQ(quote.bid_price % tick, 0);
  EXPECT_EQ(quote.ask_price % tick, 0);
}

TEST(AsPricerTest, FloorCeilPriceToTick) {
  constexpr trading::Price kTick = trading::kPriceTick;

  // Exact multiples stay put.
  EXPECT_EQ(FloorPriceToTick(123'400, kTick), 123'400);
  EXPECT_EQ(CeilPriceToTick(123'400, kTick), 123'400);
  EXPECT_EQ(FloorPriceToTick(10'000, 50), 10'000);
  EXPECT_EQ(CeilPriceToTick(10'000, 50), 10'000);

  // Between ticks: floor down, ceil up.
  EXPECT_EQ(FloorPriceToTick(123'450, kTick), 123'400);
  EXPECT_EQ(CeilPriceToTick(123'450, kTick), 123'500);
  EXPECT_EQ(FloorPriceToTick(123'401, kTick), 123'400);
  EXPECT_EQ(CeilPriceToTick(123'401, kTick), 123'500);
  EXPECT_EQ(FloorPriceToTick(123'499, 50), 123'450);
  EXPECT_EQ(CeilPriceToTick(123'499, 50), 123'500);

  // Near-zero prices never underflow below zero.
  EXPECT_EQ(FloorPriceToTick(0, kTick), 0);
  EXPECT_EQ(CeilPriceToTick(0, kTick), 0);
  EXPECT_EQ(FloorPriceToTick(99, kTick), 0);
  EXPECT_EQ(CeilPriceToTick(1, kTick), 100);
  EXPECT_EQ(FloorPriceToTick(-150, kTick), 0);
  EXPECT_EQ(CeilPriceToTick(-150, kTick), 0);
  EXPECT_EQ(FloorPriceToTick(std::numeric_limits<trading::Price>::min(),
                             kTick),
            0);
  EXPECT_EQ(CeilPriceToTick(std::numeric_limits<trading::Price>::min(),
                            kTick),
            0);

  // Non-positive tick leaves positive prices unchanged without crashing.
  EXPECT_EQ(FloorPriceToTick(12'345, 0), 12'345);
  EXPECT_EQ(CeilPriceToTick(12'345, 0), 12'345);
  EXPECT_EQ(FloorPriceToTick(12'345, -100), 12'345);
  EXPECT_EQ(CeilPriceToTick(12'345, -100), 12'345);

  // Near int64 max: no signed overflow, results remain tick-aligned.
  constexpr trading::Price kMax = std::numeric_limits<trading::Price>::max();
  const trading::Price floor_max = FloorPriceToTick(kMax, kTick);
  const trading::Price ceil_max = CeilPriceToTick(kMax - 10, kTick);
  EXPECT_LE(floor_max, kMax);
  EXPECT_EQ(floor_max % kTick, 0);
  EXPECT_LE(ceil_max, kMax);
  EXPECT_EQ(ceil_max % kTick, 0);

  // CeilPriceToTick saturates at INT64_MAX and INT64_MAX - 1.
  const trading::Price saturated = kMax - (kMax % kTick);
  EXPECT_EQ(CeilPriceToTick(kMax, kTick), saturated);
  EXPECT_EQ(CeilPriceToTick(kMax - 1, kTick), saturated);
  EXPECT_EQ(saturated % kTick, 0);
  EXPECT_LE(saturated, kMax);
}

TEST(AsPricerTest, BaselineHalfSpreadExplicit) {
  AsPricerConfig cfg;
  cfg.gamma = 1.0;
  cfg.kappa_rel = 1500.0;
  cfg.horizon_tau_sec = 1.0;
  AvellanedaStoikovPricer pricer(cfg);

  const AsQuoteOutput quote = pricer.ComputeQuote(100.0, 0.0, 0);
  ASSERT_TRUE(quote.valid);
  ExpectWellFormed(quote, cfg.tick_size);

  EXPECT_DOUBLE_EQ(quote.reservation_price, 100.0);
  EXPECT_DOUBLE_EQ(quote.half_spread_rel, std::log1p(1.0 / 1500.0));
  EXPECT_NEAR(quote.half_spread_bps, kBaselineHalfSpreadBps, 0.01);
  EXPECT_NEAR(quote.half_spread_bps, 6.6644, 0.01);
  EXPECT_EQ(quote.bid_qty, cfg.base_quote_qty);
  EXPECT_EQ(quote.ask_qty, cfg.base_quote_qty);
  EXPECT_NEAR(quote.raw_bid, 100.0 * std::exp(-quote.half_spread_rel), 1e-12);
  EXPECT_NEAR(quote.raw_ask, 100.0 * std::exp(quote.half_spread_rel), 1e-12);
}

TEST(AsPricerTest, SpreadConsistentAcrossPriceLevels) {
  AvellanedaStoikovPricer pricer;

  for (const double variance : {0.0, 1e-3, 1e-2}) {
    const double fair_prices[] = {1.0, 100.0, 1000.0};
    std::vector<AsQuoteOutput> quotes;
    for (double fair : fair_prices) {
      quotes.push_back(pricer.ComputeQuote(fair, variance, 0));
      ASSERT_NO_FATAL_FAILURE(ExpectWellFormed(quotes.back(),
                                               pricer.config().tick_size));
    }
    for (const AsQuoteOutput& quote : quotes) {
      EXPECT_NEAR(quote.half_spread_bps, quotes[0].half_spread_bps, 1e-12);
      EXPECT_NEAR(quote.half_spread_rel, quotes[0].half_spread_rel, 1e-15);
    }
    const double expected_delta =
        0.5 * variance + std::log1p(1.0 / 1500.0);
    EXPECT_NEAR(quotes[0].half_spread_rel, expected_delta, 1e-15);
    EXPECT_NEAR(quotes[0].half_spread_bps, expected_delta * 1e4, 1e-9);
  }

  // Realistic off-integer prices also keep the same bps spread.
  const AsQuoteOutput one = pricer.ComputeQuote(1.23, 1e-3, 0);
  const AsQuoteOutput hundred = pricer.ComputeQuote(123.45, 1e-3, 0);
  const AsQuoteOutput thousand = pricer.ComputeQuote(1234.56, 1e-3, 0);
  ASSERT_TRUE(one.valid);
  ASSERT_TRUE(hundred.valid);
  ASSERT_TRUE(thousand.valid);
  EXPECT_NEAR(one.half_spread_bps, hundred.half_spread_bps, 1e-12);
  EXPECT_NEAR(hundred.half_spread_bps, thousand.half_spread_bps, 1e-12);
}

TEST(AsPricerTest, DirectionalInventorySkew) {
  AsPricerConfig cfg;
  cfg.gamma = 1.0;
  cfg.horizon_tau_sec = 1.0;
  cfg.max_abs_inventory = 1000;
  AvellanedaStoikovPricer pricer(cfg);

  const double fair = 100.0;
  const double variance = 1e-3;  // risk_var_tau = 1e-3

  const AsQuoteOutput flat = pricer.ComputeQuote(fair, variance, 0);
  const AsQuoteOutput long_half = pricer.ComputeQuote(fair, variance, 500);
  const AsQuoteOutput long_full = pricer.ComputeQuote(fair, variance, 1000);
  const AsQuoteOutput long_clamped = pricer.ComputeQuote(fair, variance, 5000);
  const AsQuoteOutput short_half = pricer.ComputeQuote(fair, variance, -500);
  const AsQuoteOutput short_full = pricer.ComputeQuote(fair, variance, -1000);

  ASSERT_TRUE(flat.valid);
  ASSERT_TRUE(long_half.valid);
  ASSERT_TRUE(long_full.valid);
  ASSERT_TRUE(long_clamped.valid);
  ASSERT_TRUE(short_half.valid);
  ASSERT_TRUE(short_full.valid);

  // Zero inventory leaves reservation price at fair value.
  EXPECT_DOUBLE_EQ(flat.reservation_price, fair);

  // Long inventory lowers r (encourages sells); short raises r (encourages buys).
  EXPECT_LT(long_half.reservation_price, flat.reservation_price);
  EXPECT_LT(long_full.reservation_price, long_half.reservation_price);
  EXPECT_GT(short_half.reservation_price, flat.reservation_price);
  EXPECT_GT(short_full.reservation_price, short_half.reservation_price);

  // q_norm is clamped to [-1, 1].
  EXPECT_DOUBLE_EQ(long_clamped.reservation_price,
                   long_full.reservation_price);

  // Exact exponential mapping with clamped exponent.
  EXPECT_NEAR(long_full.reservation_price,
              fair * std::exp(-1.0 * variance * cfg.horizon_tau_sec), 1e-12);
  EXPECT_NEAR(short_full.reservation_price,
              fair * std::exp(1.0 * variance * cfg.horizon_tau_sec), 1e-12);

  // Long and short reservations are symmetric around fair value.
  EXPECT_NEAR(long_full.reservation_price * short_full.reservation_price,
              fair * fair, 1e-9);

  for (const AsQuoteOutput& quote :
       {flat, long_half, long_full, long_clamped, short_half, short_full}) {
    ExpectWellFormed(quote, cfg.tick_size);
  }
}

TEST(AsPricerTest, ExtremeVarianceAndGammaStaySafe) {
  const double fair = 100.0;
  const std::vector<AsPricerConfig> configs = [] {
    std::vector<AsPricerConfig> list;

    AsPricerConfig high_variance;
    high_variance.gamma = 1.0;
    high_variance.horizon_tau_sec = 10.0;
    list.push_back(high_variance);

    AsPricerConfig high_gamma;
    high_gamma.gamma = 1e6;
    high_gamma.horizon_tau_sec = 10.0;
    list.push_back(high_gamma);

    AsPricerConfig both_extreme;
    both_extreme.gamma = 1e308;
    both_extreme.horizon_tau_sec = 1e308;
    list.push_back(both_extreme);

    return list;
  }();

  const std::vector<double> variances = {1e6, 1e12, 1e300,
                                         std::numeric_limits<double>::max()};

  for (const AsPricerConfig& cfg : configs) {
    AvellanedaStoikovPricer pricer(cfg);
    for (const double variance : variances) {
      for (const trading::Qty position : {-1000, 0, 1000}) {
        AsQuoteOutput quote;
        ASSERT_NO_THROW(
            { quote = pricer.ComputeQuote(fair, variance, position); });
        ASSERT_TRUE(quote.valid);
        EXPECT_TRUE(std::isfinite(quote.reservation_price));
        EXPECT_TRUE(std::isfinite(quote.half_spread_rel));
        EXPECT_TRUE(std::isfinite(quote.half_spread_bps));
        EXPECT_TRUE(std::isfinite(quote.raw_bid));
        EXPECT_TRUE(std::isfinite(quote.raw_ask));
        EXPECT_GT(quote.raw_bid, 0.0);
        EXPECT_LT(quote.raw_bid, quote.raw_ask);
        EXPECT_GT(quote.bid_price, 0);
        EXPECT_LT(quote.bid_price, quote.ask_price);
        EXPECT_GE(quote.bid_price, pricer.config().tick_size);
        EXPECT_GE(quote.ask_price, quote.bid_price + pricer.config().tick_size);
        EXPECT_LE(quote.half_spread_rel, 0.5 + 1e-12);
      }
    }
  }
}

TEST(AsPricerTest, VeryLowPriceMaintainsTickFloorAndStrictOrdering) {
  AsPricerConfig cfg;
  cfg.delta_min_bps = 0.0;
  cfg.delta_max_bps = 0.0;
  AvellanedaStoikovPricer zero_spread(cfg);

  const AsQuoteOutput quote = zero_spread.ComputeQuote(0.005, 0.0, 0);
  ASSERT_TRUE(quote.valid);
  ExpectWellFormed(quote, cfg.tick_size);
  EXPECT_GE(quote.bid_price, trading::kPriceTick);
  EXPECT_GE(quote.ask_price, quote.bid_price + trading::kPriceTick);
  EXPECT_DOUBLE_EQ(quote.raw_bid, quote.raw_ask);
  EXPECT_DOUBLE_EQ(quote.half_spread_rel, 0.0);

  // Default config at a very low price: raw bid underflows below one tick.
  AvellanedaStoikovPricer default_pricer;
  for (const double fair : {0.0001, 0.005, 0.01, 0.015}) {
    const AsQuoteOutput low = default_pricer.ComputeQuote(fair, 0.0, 0);
    ASSERT_TRUE(low.valid);
    ExpectWellFormed(low, default_pricer.config().tick_size);
    EXPECT_LT(low.raw_bid, low.raw_ask);
    EXPECT_GE(low.bid_price, trading::kPriceTick);
    EXPECT_GE(low.ask_price, low.bid_price + trading::kPriceTick);
  }
}

TEST(AsPricerTest, InvalidInputsRejectedCleanly) {
  AvellanedaStoikovPricer pricer;
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  const double max = std::numeric_limits<double>::max();

  const double bad_fairs[] = {nan, inf, -inf, 0.0, -0.01, 1e300, max};
  for (const double fair : bad_fairs) {
    AsQuoteOutput quote;
    ASSERT_NO_THROW({ quote = pricer.ComputeQuote(fair, 0.0, 0); });
    EXPECT_FALSE(quote.valid);
    EXPECT_EQ(quote.bid_price, 0);
    EXPECT_EQ(quote.ask_price, 0);
  }

  const double bad_variances[] = {nan, inf, -inf, -1e-6, -1e6};
  for (const double variance : bad_variances) {
    AsQuoteOutput quote;
    ASSERT_NO_THROW({ quote = pricer.ComputeQuote(100.0, variance, 0); });
    EXPECT_FALSE(quote.valid);
  }

  // Prices above max_safe_price are rejected before fixed-point conversion.
  AsPricerConfig safe_cfg;
  safe_cfg.max_safe_price = 50.0;
  AvellanedaStoikovPricer safe_pricer(safe_cfg);
  EXPECT_FALSE(safe_pricer.ComputeQuote(60.0, 0.0, 0).valid);
  EXPECT_TRUE(safe_pricer.ComputeQuote(10.0, 0.0, 0).valid);

  // A custom max_safe_price above the cap is clamped to 1e14.
  AsPricerConfig huge_cfg;
  huge_cfg.max_safe_price = 1e30;
  AvellanedaStoikovPricer huge_pricer(huge_cfg);
  EXPECT_LE(huge_pricer.config().max_safe_price, 1e14);
  EXPECT_FALSE(huge_pricer.ComputeQuote(1e15, 0.0, 0).valid);
}

TEST(AsPricerTest, ExtraSpreadWidensAndClamps) {
  AvellanedaStoikovPricer pricer;

  const AsQuoteOutput base = pricer.ComputeQuote(100.0, 0.0, 0);
  const AsQuoteOutput wider = pricer.ComputeQuote(100.0, 0.0, 0, 20.0);
  ASSERT_TRUE(base.valid);
  ASSERT_TRUE(wider.valid);

  EXPECT_NEAR(wider.half_spread_bps, base.half_spread_bps + 20.0, 1e-9);
  EXPECT_DOUBLE_EQ(wider.reservation_price, base.reservation_price);
  EXPECT_LT(wider.raw_bid, base.raw_bid);
  EXPECT_GT(wider.raw_ask, base.raw_ask);
  EXPECT_LE(wider.bid_price, base.bid_price);
  EXPECT_GE(wider.ask_price, base.ask_price);

  // Zero, negative, and non-finite extra spreads leave the base quote intact.
  for (const double extra : {0.0, -5.0,
                             std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity()}) {
    const AsQuoteOutput same = pricer.ComputeQuote(100.0, 0.0, 0, extra);
    ASSERT_TRUE(same.valid);
    EXPECT_DOUBLE_EQ(same.half_spread_bps, base.half_spread_bps);
    EXPECT_EQ(same.bid_price, base.bid_price);
    EXPECT_EQ(same.ask_price, base.ask_price);
  }

  // Large extra spread clamps at delta_max_bps (500 bps by default).
  const AsQuoteOutput clamped = pricer.ComputeQuote(100.0, 0.0, 0, 1e9);
  ASSERT_TRUE(clamped.valid);
  ExpectWellFormed(clamped, pricer.config().tick_size);
  EXPECT_NEAR(clamped.half_spread_bps, 500.0, 1e-9);
}

TEST(AsPricerTest, ConfigDefaultsAndSanitization) {
  AvellanedaStoikovPricer defaults;
  const AsPricerConfig& def = defaults.config();
  EXPECT_DOUBLE_EQ(def.gamma, 1.0);
  EXPECT_DOUBLE_EQ(def.kappa_rel, 1500.0);
  EXPECT_DOUBLE_EQ(def.horizon_tau_sec, 1.0);
  EXPECT_DOUBLE_EQ(def.delta_min_bps, 1.0);
  EXPECT_DOUBLE_EQ(def.delta_max_bps, 500.0);
  EXPECT_DOUBLE_EQ(def.max_reservation_exponent, 0.5);
  EXPECT_EQ(def.max_abs_inventory, 1000);
  EXPECT_EQ(def.base_quote_qty, 100);
  EXPECT_EQ(def.tick_size, trading::kPriceTick);
  EXPECT_DOUBLE_EQ(def.max_safe_price, 1e12);

  AsPricerConfig bad;
  bad.gamma = -1.0;
  bad.kappa_rel = 0.0;
  bad.horizon_tau_sec = -1.0;
  bad.delta_min_bps = -5.0;
  bad.delta_max_bps = std::numeric_limits<double>::quiet_NaN();
  bad.max_reservation_exponent = 0.0;
  bad.max_abs_inventory = -10;
  bad.base_quote_qty = -5;
  bad.tick_size = 0;
  bad.max_safe_price = 1e30;
  AvellanedaStoikovPricer sanitized(bad);
  const AsPricerConfig& s = sanitized.config();
  EXPECT_TRUE(IsFinitePositive(s.gamma));
  EXPECT_TRUE(IsFinitePositive(s.kappa_rel));
  EXPECT_TRUE(IsFinitePositive(s.horizon_tau_sec));
  EXPECT_GE(s.delta_min_bps, 0.0);
  EXPECT_GE(s.delta_max_bps, 0.0);
  EXPECT_GT(s.max_reservation_exponent, 0.0);
  EXPECT_GE(s.max_abs_inventory, 0);
  EXPECT_GE(s.base_quote_qty, 0);
  EXPECT_GT(s.tick_size, 0);
  EXPECT_LE(s.max_safe_price, 1e14);
  EXPECT_GT(s.max_safe_price, 0.0);

  // Sanitized pricer still produces well-formed quotes.
  const AsQuoteOutput quote = sanitized.ComputeQuote(100.0, 1e-3, 250);
  ExpectWellFormed(quote, s.tick_size);
  EXPECT_EQ(quote.bid_qty, s.base_quote_qty);
  EXPECT_EQ(quote.ask_qty, s.base_quote_qty);

  // max_abs_inventory == 0 disables inventory skew (q_norm == 0).
  AsPricerConfig no_inventory;
  no_inventory.max_abs_inventory = 0;
  AvellanedaStoikovPricer flat_pricer(no_inventory);
  const AsQuoteOutput flat =
      flat_pricer.ComputeQuote(100.0, 1e-3, 5000);
  ASSERT_TRUE(flat.valid);
  EXPECT_DOUBLE_EQ(flat.reservation_price, 100.0);
}

TEST(AsPricerTest, DeltaBoundsCappedAndOrdered) {
  // delta_min_bps above the hard cap is clamped to 5000 bps.
  AsPricerConfig high_min;
  high_min.delta_min_bps = 10000.0;
  high_min.delta_max_bps = 20000.0;
  AvellanedaStoikovPricer capped(high_min);
  EXPECT_LE(capped.config().delta_min_bps, 5000.0);
  EXPECT_LE(capped.config().delta_max_bps, 5000.0);
  EXPECT_LE(capped.config().delta_min_bps, capped.config().delta_max_bps);
  const AsQuoteOutput quote = capped.ComputeQuote(100.0, 0.0, 0);
  ExpectWellFormed(quote, capped.config().tick_size);
  EXPECT_LE(quote.half_spread_bps, 5000.0 + 1e-9);

  // delta_min_bps > delta_max_bps is resolved to delta_min <= delta_max.
  AsPricerConfig inverted;
  inverted.delta_min_bps = 800.0;
  inverted.delta_max_bps = 200.0;
  AvellanedaStoikovPricer ordered(inverted);
  EXPECT_LE(ordered.config().delta_min_bps, ordered.config().delta_max_bps);
  const AsQuoteOutput ordered_quote = ordered.ComputeQuote(100.0, 0.0, 0);
  ExpectWellFormed(ordered_quote, ordered.config().tick_size);
  EXPECT_LE(ordered_quote.half_spread_bps, 200.0 + 1e-9);
}

TEST(AsPricerTest, SubnormalGammaStaysStable) {
  for (const double gamma : {1e-310, 1e-320}) {
    AsPricerConfig cfg;
    cfg.gamma = gamma;
    cfg.kappa_rel = 1500.0;
    AvellanedaStoikovPricer pricer(cfg);

    const AsQuoteOutput quote = pricer.ComputeQuote(100.0, 0.0, 0);
    EXPECT_TRUE(quote.valid);
    ExpectWellFormed(quote, cfg.tick_size);
    EXPECT_TRUE(std::isfinite(quote.reservation_price));
    EXPECT_TRUE(std::isfinite(quote.half_spread_rel));
    EXPECT_TRUE(std::isfinite(quote.half_spread_bps));
    EXPECT_NEAR(quote.half_spread_bps, 1e4 / 1500.0, 0.1);
    EXPECT_GT(quote.half_spread_bps, 6.5);
    EXPECT_LT(quote.half_spread_bps, 6.8);
  }
}

TEST(AsPricerTest, MaxReservationExponentCappedAt50) {
  AsPricerConfig cfg;
  cfg.max_reservation_exponent = 1000.0;
  AvellanedaStoikovPricer pricer(cfg);
  EXPECT_LE(pricer.config().max_reservation_exponent, 50.0);
  EXPECT_GT(pricer.config().max_reservation_exponent, 0.0);

  const AsQuoteOutput quote = pricer.ComputeQuote(100.0, 1e-3, 1000);
  ExpectWellFormed(quote, pricer.config().tick_size);
}

TEST(AsPricerTest, ExtremePositionValuesStaySafe) {
  AvellanedaStoikovPricer pricer;
  constexpr trading::Qty kQtyMax = std::numeric_limits<trading::Qty>::max();
  constexpr trading::Qty kQtyMin = std::numeric_limits<trading::Qty>::min();

  for (const trading::Qty position : {kQtyMax, kQtyMin, kQtyMax / 2,
                                      kQtyMin / 2}) {
    const AsQuoteOutput quote = pricer.ComputeQuote(100.0, 1e-3, position);
    ASSERT_TRUE(quote.valid);
    ExpectWellFormed(quote, pricer.config().tick_size);
    EXPECT_TRUE(std::isfinite(quote.reservation_price));
    EXPECT_TRUE(std::isfinite(quote.raw_bid));
    EXPECT_TRUE(std::isfinite(quote.raw_ask));
  }
}

TEST(AsPricerTest, SoftLimitTapersIncreasingSideLinearly) {
  AsPricerConfig cfg;
  cfg.max_abs_inventory = 1000;
  cfg.soft_inventory_limit = 700;
  cfg.base_quote_qty = 100;
  AvellanedaStoikovPricer pricer(cfg);

  // Inside soft limit: full base qty on both sides.
  const AsQuoteOutput inside = pricer.ComputeQuote(100.0, 0.0, 700);
  ASSERT_TRUE(inside.valid);
  EXPECT_EQ(inside.bid_qty, 100);
  EXPECT_EQ(inside.ask_qty, 100);

  // Halfway between soft and hard: increasing (bid) side tapers to 50 while
  // inventory-reducing (ask) side stays full.
  const AsQuoteOutput mid = pricer.ComputeQuote(100.0, 0.0, 850);
  ASSERT_TRUE(mid.valid);
  EXPECT_EQ(mid.bid_qty, 50);
  EXPECT_EQ(mid.ask_qty, 100);

  // At hard limit: increasing side zero, reducing side full.
  const AsQuoteOutput at_hard = pricer.ComputeQuote(100.0, 0.0, 1000);
  ASSERT_TRUE(at_hard.valid);
  EXPECT_EQ(at_hard.bid_qty, 0);
  EXPECT_EQ(at_hard.ask_qty, 100);

  // Beyond hard limit stays zero.
  const AsQuoteOutput beyond = pricer.ComputeQuote(100.0, 0.0, 1500);
  EXPECT_EQ(beyond.bid_qty, 0);
  EXPECT_EQ(beyond.ask_qty, 100);

  // Symmetric short side.
  const AsQuoteOutput short_mid = pricer.ComputeQuote(100.0, 0.0, -850);
  EXPECT_EQ(short_mid.bid_qty, 100);
  EXPECT_EQ(short_mid.ask_qty, 50);
  const AsQuoteOutput short_hard = pricer.ComputeQuote(100.0, 0.0, -1000);
  EXPECT_EQ(short_hard.bid_qty, 100);
  EXPECT_EQ(short_hard.ask_qty, 0);
}

TEST(AsPricerTest, TaperRespectsMinQuoteQtyAndHeadroom) {
  AsPricerConfig cfg;
  cfg.max_abs_inventory = 1000;
  cfg.soft_inventory_limit = 700;
  cfg.base_quote_qty = 100;
  cfg.min_quote_qty = 20;
  AvellanedaStoikovPricer pricer(cfg);

  // span=300; excess=251 -> floor(100*49/300)=16, bumped to min 20.
  const AsQuoteOutput bumped = pricer.ComputeQuote(100.0, 0.0, 951);
  EXPECT_EQ(bumped.bid_qty, 20);
  EXPECT_EQ(bumped.ask_qty, 100);

  // excess=270 -> floor(100*30/300)=10, bumped to min 20.
  const AsQuoteOutput near_hard = pricer.ComputeQuote(100.0, 0.0, 970);
  EXPECT_EQ(near_hard.bid_qty, 20);

  // excess=299 -> floor(100*1/300)=0 stays 0 (zero is not bumped).
  const AsQuoteOutput tiny = pricer.ComputeQuote(100.0, 0.0, 999);
  EXPECT_EQ(tiny.bid_qty, 0);

  // Min bump never exceeds hard headroom: 970 + 29 nt = 999 -> headroom 1.
  const AsQuoteOutput clamped =
      pricer.ComputeQuote(100.0, 0.0, 970, 0.0, 29, 0);
  EXPECT_EQ(clamped.bid_qty, 1);
  EXPECT_EQ(clamped.ask_qty, 100);
}

TEST(AsPricerTest, HardLimitHeadroomIncludesNonTerminalQty) {
  AsPricerConfig cfg;
  cfg.max_abs_inventory = 1000;
  cfg.soft_inventory_limit = 700;
  cfg.base_quote_qty = 100;
  AvellanedaStoikovPricer pricer(cfg);

  // position 0 + nt_bid 950 -> buy headroom 50 clamps bid qty.
  const AsQuoteOutput partial_buy =
      pricer.ComputeQuote(100.0, 0.0, 0, 0.0, 950, 0);
  ASSERT_TRUE(partial_buy.valid);
  EXPECT_EQ(partial_buy.bid_qty, 50);
  EXPECT_EQ(partial_buy.ask_qty, 100);

  // position + nt_bid == max -> bid qty 0.
  const AsQuoteOutput full_buy =
      pricer.ComputeQuote(100.0, 0.0, 600, 0.0, 400, 0);
  EXPECT_EQ(full_buy.bid_qty, 0);
  EXPECT_EQ(full_buy.ask_qty, 100);

  // Symmetric sell side.
  const AsQuoteOutput partial_sell =
      pricer.ComputeQuote(100.0, 0.0, 0, 0.0, 0, 950);
  EXPECT_EQ(partial_sell.bid_qty, 100);
  EXPECT_EQ(partial_sell.ask_qty, 50);

  const AsQuoteOutput full_sell =
      pricer.ComputeQuote(100.0, 0.0, -600, 0.0, 0, 400);
  EXPECT_EQ(full_sell.bid_qty, 100);
  EXPECT_EQ(full_sell.ask_qty, 0);

  // Negative non-terminal qty is treated as zero.
  const AsQuoteOutput neg_nt =
      pricer.ComputeQuote(100.0, 0.0, 0, 0.0, -500, -500);
  EXPECT_EQ(neg_nt.bid_qty, 100);
  EXPECT_EQ(neg_nt.ask_qty, 100);

  // max_abs_inventory == 0 disables quoting entirely.
  AsPricerConfig zero;
  zero.max_abs_inventory = 0;
  AvellanedaStoikovPricer disabled(zero);
  const AsQuoteOutput no_quotes = disabled.ComputeQuote(100.0, 0.0, 0);
  ASSERT_TRUE(no_quotes.valid);
  EXPECT_EQ(no_quotes.bid_qty, 0);
  EXPECT_EQ(no_quotes.ask_qty, 0);
}

TEST(AsPricerTest, SoftLimitAndMinQtySanitization) {
  AsPricerConfig negative;
  negative.max_abs_inventory = 500;
  negative.soft_inventory_limit = -10;
  negative.min_quote_qty = -5;
  AvellanedaStoikovPricer p1(negative);
  EXPECT_EQ(p1.config().soft_inventory_limit, 0);
  EXPECT_EQ(p1.config().min_quote_qty, 0);

  AsPricerConfig overshoot;
  overshoot.max_abs_inventory = 500;
  overshoot.soft_inventory_limit = 900;
  AvellanedaStoikovPricer p2(overshoot);
  EXPECT_EQ(p2.config().soft_inventory_limit, 500);
  // soft == max means span 0: any long position tapers increasing side to 0.
  const AsQuoteOutput q = p2.ComputeQuote(100.0, 0.0, 501);
  EXPECT_EQ(q.bid_qty, 0);
  EXPECT_EQ(q.ask_qty, 100);

  // soft == 0 starts tapering immediately above flat inventory.
  AsPricerConfig zero_soft;
  zero_soft.max_abs_inventory = 1000;
  zero_soft.soft_inventory_limit = 0;
  zero_soft.base_quote_qty = 100;
  AvellanedaStoikovPricer p3(zero_soft);
  const AsQuoteOutput at_zero = p3.ComputeQuote(100.0, 0.0, 0);
  EXPECT_EQ(at_zero.bid_qty, 100);
  const AsQuoteOutput just_over = p3.ComputeQuote(100.0, 0.0, 1);
  EXPECT_EQ(just_over.bid_qty, 99);  // floor(100 * 999 / 1000)
  const AsQuoteOutput short_over = p3.ComputeQuote(100.0, 0.0, -1);
  EXPECT_EQ(short_over.bid_qty, 100);
  EXPECT_EQ(short_over.ask_qty, 99);
}

TEST(AsPricerTest, MinQuoteQtyClampedToBaseQuoteQty) {
  AsPricerConfig cfg;
  cfg.max_abs_inventory = 1000;
  cfg.soft_inventory_limit = 500;
  cfg.base_quote_qty = 50;
  cfg.min_quote_qty = 200;
  AvellanedaStoikovPricer pricer(cfg);
  EXPECT_EQ(pricer.config().min_quote_qty, 50);
  EXPECT_EQ(pricer.config().base_quote_qty, 50);

  trading::Qty prev_bid = 50;
  for (trading::Qty pos = 500; pos <= 1000; pos += 10) {
    const AsQuoteOutput quote = pricer.ComputeQuote(100.0, 0.0, pos);
    ASSERT_TRUE(quote.valid);
    EXPECT_LE(quote.bid_qty, pricer.config().base_quote_qty);
    EXPECT_LE(quote.bid_qty, prev_bid);  // monotone non-increasing taper
    EXPECT_EQ(quote.ask_qty, 50);
    prev_bid = quote.bid_qty;
  }
  EXPECT_EQ(prev_bid, 0);
}

TEST(AsPricerTest, ExtremeInventoryConfigOverflowSafe) {
  constexpr trading::Qty kQtyMax = std::numeric_limits<trading::Qty>::max();
  constexpr trading::Qty kQtyMin = std::numeric_limits<trading::Qty>::min();
  AsPricerConfig cfg;
  cfg.max_abs_inventory = kQtyMax;
  cfg.soft_inventory_limit = 0;
  cfg.base_quote_qty = kQtyMax;
  cfg.min_quote_qty = kQtyMax;
  AvellanedaStoikovPricer pricer(cfg);
  EXPECT_EQ(pricer.config().max_abs_inventory, kQtyMax);
  EXPECT_EQ(pricer.config().soft_inventory_limit, 0);
  EXPECT_EQ(pricer.config().base_quote_qty, kQtyMax);
  EXPECT_EQ(pricer.config().min_quote_qty, kQtyMax);

  for (const trading::Qty pos : {kQtyMax, kQtyMin, kQtyMax / 2,
                                 trading::Qty{0}, trading::Qty{1},
                                 trading::Qty{-1}}) {
    for (const trading::Qty nt_bid : {trading::Qty{0}, kQtyMax}) {
      for (const trading::Qty nt_ask : {trading::Qty{0}, kQtyMax}) {
        AsQuoteOutput quote;
        ASSERT_NO_THROW({
          quote = pricer.ComputeQuote(100.0, 0.0, pos, 0.0, nt_bid, nt_ask);
        });
        ASSERT_TRUE(quote.valid);
        ExpectWellFormed(quote, pricer.config().tick_size);
        EXPECT_GE(quote.bid_qty, 0);
        EXPECT_GE(quote.ask_qty, 0);
        EXPECT_LE(quote.bid_qty, kQtyMax);
        EXPECT_LE(quote.ask_qty, kQtyMax);
        EXPECT_LT(quote.bid_price, quote.ask_price);
      }
    }
  }
}

TEST(AsPricerTest, SoftLimitEqualToHardLimitSpanZeroBoundary) {
  AsPricerConfig cfg;
  cfg.max_abs_inventory = 1000;
  cfg.soft_inventory_limit = 1000;
  cfg.base_quote_qty = 100;
  cfg.min_quote_qty = 10;
  AvellanedaStoikovPricer pricer(cfg);
  EXPECT_EQ(pricer.config().soft_inventory_limit, 1000);

  const AsQuoteOutput flat = pricer.ComputeQuote(100.0, 0.0, 0);
  EXPECT_EQ(flat.bid_qty, 100);
  EXPECT_EQ(flat.ask_qty, 100);

  // Inside the hard limit the bid is clamped by remaining headroom.
  const AsQuoteOutput inside = pricer.ComputeQuote(100.0, 0.0, 999);
  EXPECT_EQ(inside.bid_qty, 1);
  EXPECT_EQ(inside.ask_qty, 100);

  const AsQuoteOutput at_hard = pricer.ComputeQuote(100.0, 0.0, 1000);
  EXPECT_EQ(at_hard.bid_qty, 0);
  EXPECT_EQ(at_hard.ask_qty, 100);

  // Beyond the hard limit: zero span taper returns 0 without min_quote_qty
  // bump while the reducing side stays full.
  const AsQuoteOutput over = pricer.ComputeQuote(100.0, 0.0, 1001);
  EXPECT_EQ(over.bid_qty, 0);
  EXPECT_EQ(over.ask_qty, 100);

  const AsQuoteOutput short_over = pricer.ComputeQuote(100.0, 0.0, -1001);
  EXPECT_EQ(short_over.bid_qty, 100);
  EXPECT_EQ(short_over.ask_qty, 0);
}

TEST(AsPricerTest, ExtremeInventoryAndNonTerminalQtyOverflowSafe) {
  AvellanedaStoikovPricer pricer;
  constexpr trading::Qty kQtyMax = std::numeric_limits<trading::Qty>::max();
  constexpr trading::Qty kQtyMin = std::numeric_limits<trading::Qty>::min();
  __extension__ typedef __int128 WideInt;
  const WideInt max_inv = pricer.config().max_abs_inventory;

  const trading::Qty positions[] = {kQtyMax, kQtyMin, kQtyMax / 2,
                                    kQtyMin / 2, 0};
  const trading::Qty nts[] = {0, kQtyMax, kQtyMin, kQtyMax / 2};
  for (const trading::Qty pos : positions) {
    for (const trading::Qty nt_bid : nts) {
      for (const trading::Qty nt_ask : nts) {
        AsQuoteOutput quote;
        ASSERT_NO_THROW({
          quote = pricer.ComputeQuote(100.0, 1e-3, pos, 0.0, nt_bid, nt_ask);
        });
        ASSERT_TRUE(quote.valid);
        ExpectWellFormed(quote, pricer.config().tick_size);
        EXPECT_GE(quote.bid_qty, 0);
        EXPECT_GE(quote.ask_qty, 0);
        EXPECT_LE(quote.bid_qty, pricer.config().base_quote_qty);
        EXPECT_LE(quote.ask_qty, pricer.config().base_quote_qty);

        const WideInt p = pos;
        const WideInt ntb = nt_bid > 0 ? static_cast<WideInt>(nt_bid) : 0;
        const WideInt nta = nt_ask > 0 ? static_cast<WideInt>(nt_ask) : 0;
        if (p + ntb >= max_inv) {
          EXPECT_EQ(quote.bid_qty, 0);
        }
        if (-p + nta >= max_inv) {
          EXPECT_EQ(quote.ask_qty, 0);
        }
      }
    }
  }
}

}  // namespace
