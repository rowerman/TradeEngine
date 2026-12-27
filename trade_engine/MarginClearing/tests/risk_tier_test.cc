#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <vector>

#include "margin/risk_tier.h"
#include "margin/types.h"

namespace {

using margin::Amount;
using margin::Bps;
using margin::Int128;
using margin::kBpsScale;
using margin::kClearingScale;
using margin::RiskTier;
using margin::RiskTierStatus;
using margin::RiskTierTable;
using margin::RiskTierValidationResult;

constexpr Amount S = kClearingScale;

RiskTier MakeTier(Amount max_notional, std::int64_t leverage, Bps mm_bps,
                  Bps fee_bps, Amount maint_amount = 0) {
  RiskTier tier;
  tier.max_notional = max_notional;
  tier.max_leverage = leverage;
  tier.maint_margin_bps = mm_bps;
  tier.close_fee_bps = fee_bps;
  tier.maint_amount = maint_amount;
  return tier;
}

RiskTierValidationResult Validate(const std::vector<RiskTier>& tiers) {
  return RiskTierTable::Validate(tiers);
}

std::vector<RiskTier> BuildValidThreeTierTable() {
  RiskTier t0 = MakeTier(10'000 * S, 100, 50, 5, 0);
  RiskTier t1 = MakeTier(100'000 * S, 50, 100, 5, 0);
  RiskTier t2 = MakeTier(1'000'000 * S, 20, 250, 5, 0);

  Amount d1 = -1;
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(t0, t1.maint_margin_bps, d1),
            RiskTierStatus::kOk);
  t1.maint_amount = d1;
  Amount d2 = -1;
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(t1, t2.maint_margin_bps, d2),
            RiskTierStatus::kOk);
  t2.maint_amount = d2;
  return {t0, t1, t2};
}

TEST(RiskTierTableTest, ValidMultiTierTableLoadsCleanly) {
  std::vector<RiskTier> tiers = BuildValidThreeTierTable();
  ASSERT_EQ(tiers.size(), 3u);
  EXPECT_EQ(tiers[0].maint_amount, 0);
  EXPECT_EQ(tiers[1].maint_amount, 50 * S);
  EXPECT_EQ(tiers[2].maint_amount, 1'550 * S);

  RiskTierTable table;
  EXPECT_TRUE(table.empty());
  EXPECT_EQ(table.size(), 0u);

  const RiskTierValidationResult result = table.Load(tiers);
  EXPECT_EQ(result.status, RiskTierStatus::kOk);
  EXPECT_FALSE(table.empty());
  EXPECT_EQ(table.size(), 3u);
  ASSERT_EQ(table.tiers().size(), 3u);
  for (std::size_t i = 0; i < tiers.size(); ++i) {
    EXPECT_EQ(table.tiers()[i].max_notional, tiers[i].max_notional);
    EXPECT_EQ(table.tiers()[i].max_leverage, tiers[i].max_leverage);
    EXPECT_EQ(table.tiers()[i].maint_margin_bps, tiers[i].maint_margin_bps);
    EXPECT_EQ(table.tiers()[i].close_fee_bps, tiers[i].close_fee_bps);
    EXPECT_EQ(table.tiers()[i].maint_amount, tiers[i].maint_amount);
  }
}

TEST(RiskTierTableTest, EmptyTableRejected) {
  EXPECT_EQ(Validate({}).status, RiskTierStatus::kEmpty);
  RiskTierTable table;
  const RiskTierValidationResult result = table.Load({});
  EXPECT_EQ(result.status, RiskTierStatus::kEmpty);
  EXPECT_TRUE(table.empty());
}

TEST(RiskTierTableTest, InvalidNotionalOrderRejected) {
  // Non-positive first bound.
  EXPECT_EQ(Validate({MakeTier(0, 100, 50, 5)}).status,
            RiskTierStatus::kInvalidNotionalOrder);
  EXPECT_EQ(Validate({MakeTier(-1, 100, 50, 5)}).status,
            RiskTierStatus::kInvalidNotionalOrder);

  // Non-increasing bound on tier 1.
  const auto duplicate = Validate(
      {MakeTier(1000 * S, 100, 50, 5), MakeTier(1000 * S, 50, 100, 5, 5 * S)});
  EXPECT_EQ(duplicate.status, RiskTierStatus::kInvalidNotionalOrder);
  EXPECT_EQ(duplicate.tier_index, 1u);

  const auto decreasing = Validate(
      {MakeTier(2000 * S, 100, 50, 5), MakeTier(1000 * S, 50, 100, 5, 10 * S)});
  EXPECT_EQ(decreasing.status, RiskTierStatus::kInvalidNotionalOrder);
  EXPECT_EQ(decreasing.tier_index, 1u);
}

TEST(RiskTierTableTest, InvalidLeverageRejected) {
  const auto zero = Validate({MakeTier(1000 * S, 0, 50, 5)});
  EXPECT_EQ(zero.status, RiskTierStatus::kInvalidLeverage);
  EXPECT_EQ(zero.tier_index, 0u);

  const auto negative = Validate({MakeTier(1000 * S, -10, 50, 5)});
  EXPECT_EQ(negative.status, RiskTierStatus::kInvalidLeverage);
  EXPECT_EQ(negative.tier_index, 0u);

  // Valid tier 0 followed by invalid leverage on tier 1.
  const auto second = Validate(
      {MakeTier(1000 * S, 100, 50, 5), MakeTier(2000 * S, 0, 100, 5, 5 * S)});
  EXPECT_EQ(second.status, RiskTierStatus::kInvalidLeverage);
  EXPECT_EQ(second.tier_index, 1u);
}

TEST(RiskTierTableTest, InvalidMarginOrFeeRejected) {
  EXPECT_EQ(Validate({MakeTier(1000 * S, 10, 0, 5)}).status,
            RiskTierStatus::kInvalidMarginOrFee);
  EXPECT_EQ(Validate({MakeTier(1000 * S, 10, -1, 5)}).status,
            RiskTierStatus::kInvalidMarginOrFee);
  EXPECT_EQ(Validate({MakeTier(1000 * S, 10, 50, -1)}).status,
            RiskTierStatus::kInvalidMarginOrFee);
  // maint + fee == kBpsScale.
  EXPECT_EQ(Validate({MakeTier(1000 * S, 1, 6'000, 4'000)}).status,
            RiskTierStatus::kInvalidMarginOrFee);
  // maint + fee > kBpsScale.
  EXPECT_EQ(Validate({MakeTier(1000 * S, 1, 6'000, 4'001)}).status,
            RiskTierStatus::kInvalidMarginOrFee);
  // maint alone >= kBpsScale.
  EXPECT_EQ(Validate({MakeTier(1000 * S, 1, kBpsScale, 0)}).status,
            RiskTierStatus::kInvalidMarginOrFee);

  const auto second = Validate({MakeTier(1000 * S, 100, 50, 5),
                                MakeTier(2000 * S, 50, 0, 5, 5 * S)});
  EXPECT_EQ(second.status, RiskTierStatus::kInvalidMarginOrFee);
  EXPECT_EQ(second.tier_index, 1u);
}

TEST(RiskTierTableTest, ExactImEqualsMmBoundaryRejected) {
  // (50 + 50) * 100 == 10000: IM == MM + close_fee exactly is forbidden.
  const auto exact = Validate({MakeTier(1000 * S, 100, 50, 50)});
  EXPECT_EQ(exact.status, RiskTierStatus::kImNotGreaterThanMm);
  EXPECT_EQ(exact.tier_index, 0u);

  // (60 + 50) * 100 == 11000 > 10000.
  const auto above = Validate({MakeTier(1000 * S, 100, 60, 50)});
  EXPECT_EQ(above.status, RiskTierStatus::kImNotGreaterThanMm);

  // Sum stays below kBpsScale but product exceeds it.
  const auto product_only = Validate({MakeTier(1000 * S, 200, 50, 1)});
  EXPECT_EQ(product_only.status, RiskTierStatus::kImNotGreaterThanMm);
  EXPECT_EQ(product_only.tier_index, 0u);
}

TEST(RiskTierTableTest, InvalidMaintAmountRejected) {
  // Tier 0 must have D == 0.
  const auto nonzero_first = Validate({MakeTier(1000 * S, 100, 50, 5, 1)});
  EXPECT_EQ(nonzero_first.status, RiskTierStatus::kInvalidMaintAmount);
  EXPECT_EQ(nonzero_first.tier_index, 0u);

  // Tier i > 0 must have D >= 0.
  const auto negative_second = Validate(
      {MakeTier(1000 * S, 100, 50, 5, 0),
       MakeTier(2000 * S, 50, 55, 5, -1)});
  EXPECT_EQ(negative_second.status, RiskTierStatus::kInvalidMaintAmount);
  EXPECT_EQ(negative_second.tier_index, 1u);
}

TEST(RiskTierTableTest, DiscontinuousBoundaryRejectedButOneUnitToleranceAccepted) {
  const RiskTier t0 = MakeTier(1000 * S, 100, 50, 5, 0);
  // Continuous D for tier 1 at B = 1000*S: floor(1000*S*50/10000) = 5*S.
  const Amount continuous_d = 5 * S;

  const auto jump_down = Validate(
      {t0, MakeTier(2000 * S, 50, 100, 5, continuous_d + 2)});
  EXPECT_EQ(jump_down.status, RiskTierStatus::kDiscontinuousBoundary);
  EXPECT_EQ(jump_down.tier_index, 1u);

  const auto jump_up = Validate(
      {t0, MakeTier(2000 * S, 50, 100, 5, continuous_d - 2)});
  EXPECT_EQ(jump_up.status, RiskTierStatus::kDiscontinuousBoundary);
  EXPECT_EQ(jump_up.tier_index, 1u);

  // +/-1 fixed-point rounding tolerance is allowed.
  EXPECT_EQ(Validate({t0, MakeTier(2000 * S, 50, 100, 5, continuous_d + 1)})
                .status,
            RiskTierStatus::kOk);
  EXPECT_EQ(Validate({t0, MakeTier(2000 * S, 50, 100, 5, continuous_d - 1)})
                .status,
            RiskTierStatus::kOk);
  EXPECT_EQ(Validate({t0, MakeTier(2000 * S, 50, 100, 5, continuous_d)})
                .status,
            RiskTierStatus::kOk);

  // Natural floor-division tolerance of 1: B = 9999, m: 50 -> 51.
  // prev_mm = floor(9999*50/10000) = 49, curr_mm =
  // floor(9999*51/10000) = 50, diff == 1, accepted with D from the helper.
  const RiskTier r0 = MakeTier(9'999, 100, 50, 0, 0);
  RiskTier r1 = MakeTier(20'000, 100, 51, 0, 0);
  Amount next_d = -1;
  ASSERT_EQ(RiskTierTable::ComputeNextMaintAmount(r0, 51, next_d),
            RiskTierStatus::kOk);
  EXPECT_EQ(next_d, 0);
  r1.maint_amount = next_d;
  EXPECT_EQ(Validate({r0, r1}).status, RiskTierStatus::kOk);
}

TEST(RiskTierTableTest, FailedLoadPreservesPreviousTableAtomically) {
  RiskTierTable table;
  const std::vector<RiskTier> valid = BuildValidThreeTierTable();
  ASSERT_EQ(table.Load(valid).status, RiskTierStatus::kOk);
  ASSERT_EQ(table.size(), 3u);

  // Empty replacement fails.
  EXPECT_EQ(table.Load({}).status, RiskTierStatus::kEmpty);
  EXPECT_EQ(table.size(), 3u);

  // Discontinuous replacement fails at tier 1.
  std::vector<RiskTier> bad = valid;
  bad[1].maint_amount += 100;
  const RiskTierValidationResult bad_result = table.Load(bad);
  EXPECT_EQ(bad_result.status, RiskTierStatus::kDiscontinuousBoundary);
  EXPECT_EQ(bad_result.tier_index, 1u);

  // Original contents survive intact.
  ASSERT_EQ(table.size(), 3u);
  for (std::size_t i = 0; i < valid.size(); ++i) {
    EXPECT_EQ(table.tiers()[i].max_notional, valid[i].max_notional);
    EXPECT_EQ(table.tiers()[i].max_leverage, valid[i].max_leverage);
    EXPECT_EQ(table.tiers()[i].maint_margin_bps, valid[i].maint_margin_bps);
    EXPECT_EQ(table.tiers()[i].close_fee_bps, valid[i].close_fee_bps);
    EXPECT_EQ(table.tiers()[i].maint_amount, valid[i].maint_amount);
  }
  const RiskTier* tier = table.FindTier(50'000 * S);
  ASSERT_NE(tier, nullptr);
  EXPECT_EQ(tier->max_notional, 100'000 * S);

  // Failed first load leaves the table empty.
  RiskTierTable fresh;
  EXPECT_EQ(fresh.Load({MakeTier(1000 * S, 0, 50, 5)}).status,
            RiskTierStatus::kInvalidLeverage);
  EXPECT_TRUE(fresh.empty());
  EXPECT_EQ(fresh.tiers().size(), 0u);
}

TEST(RiskTierTableTest, FindTierBoundaryLookup) {
  RiskTierTable empty;
  EXPECT_EQ(empty.FindTier(static_cast<Int128>(1)), nullptr);
  EXPECT_EQ(empty.FindTier(static_cast<Int128>(0)), nullptr);

  RiskTierTable table;
  RiskTier t0 = MakeTier(1'000 * S, 100, 50, 5, 0);
  RiskTier t1 = MakeTier(10'000 * S, 50, 100, 5, 0);
  RiskTier t2 = MakeTier(100'000 * S, 20, 250, 5, 0);
  Amount d = 0;
  ASSERT_EQ(RiskTierTable::ComputeNextMaintAmount(t0, t1.maint_margin_bps, d),
            RiskTierStatus::kOk);
  t1.maint_amount = d;
  ASSERT_EQ(RiskTierTable::ComputeNextMaintAmount(t1, t2.maint_margin_bps, d),
            RiskTierStatus::kOk);
  t2.maint_amount = d;
  ASSERT_EQ(table.Load({t0, t1, t2}).status, RiskTierStatus::kOk);

  const auto expect_tier = [&table](Int128 notional, Amount expected_max) {
    const RiskTier* tier = table.FindTier(notional);
    ASSERT_NE(tier, nullptr);
    EXPECT_EQ(tier->max_notional, expected_max);
  };

  expect_tier(static_cast<Int128>(0), 1'000 * S);
  expect_tier(static_cast<Int128>(-1), 1'000 * S);
  expect_tier(static_cast<Int128>(1), 1'000 * S);
  expect_tier(static_cast<Int128>(1'000 * S), 1'000 * S);
  expect_tier(static_cast<Int128>(1'000 * S + 1), 10'000 * S);
  expect_tier(static_cast<Int128>(10'000 * S), 10'000 * S);
  expect_tier(static_cast<Int128>(10'000 * S + 1), 100'000 * S);
  expect_tier(static_cast<Int128>(100'000 * S), 100'000 * S);
  expect_tier(static_cast<Int128>(100'000 * S + 1), 100'000 * S);
  expect_tier(margin::kInt128Max, 100'000 * S);
  expect_tier(margin::kInt128Min, 1'000 * S);
}

TEST(RiskTierTableTest, NegativeMmBoundaryDriftRejected) {
  const RiskTier t0 = MakeTier(1000, 100, 1, 0, 0);
  const RiskTier t1 = MakeTier(2000, 100, 1, 0, 1);
  const RiskTierValidationResult result = Validate({t0, t1});
  EXPECT_EQ(result.status, RiskTierStatus::kInvalidMaintAmount);
  EXPECT_EQ(result.tier_index, 1u);
}

TEST(RiskTierTableTest, ExtremeValuesHandledSafely) {
  const auto max_leverage =
      Validate({MakeTier(1000 * S, std::numeric_limits<std::int64_t>::max(),
                         50, 5)});
  EXPECT_EQ(max_leverage.status, RiskTierStatus::kImNotGreaterThanMm);
  EXPECT_EQ(max_leverage.tier_index, 0u);

  const auto max_close_fee =
      Validate({MakeTier(1000 * S, 100, 50,
                         std::numeric_limits<std::int64_t>::max())});
  EXPECT_EQ(max_close_fee.status, RiskTierStatus::kInvalidMarginOrFee);
  EXPECT_EQ(max_close_fee.tier_index, 0u);

  const Amount max_amount = std::numeric_limits<Amount>::max();
  EXPECT_EQ(Validate({MakeTier(max_amount, 100, 50, 5)}).status,
            RiskTierStatus::kOk);
  const auto near_max = Validate(
      {MakeTier(max_amount - 1, 100, 50, 5, 0),
       MakeTier(max_amount, 100, 50, 5, 0)});
  EXPECT_EQ(near_max.status, RiskTierStatus::kOk);
}

TEST(RiskTierTableTest, ExactImBelowBpsScaleAccepted) {
  // (99 + 0) * 101 == 9999 == kBpsScale - 1.
  ASSERT_EQ((99 + 0) * 101, kBpsScale - 1);
  const RiskTierValidationResult result =
      Validate({MakeTier(1000 * S, 101, 99, 0)});
  EXPECT_EQ(result.status, RiskTierStatus::kOk);
  EXPECT_EQ(result.tier_index, 0u);
}

TEST(RiskTierTableTest, ComputeNextMaintAmountBuildsContinuousTiersThatLoad) {
  const Amount bounds[] = {1'000 * S, 10'000 * S, 100'000 * S, 1'000'000 * S};
  const Bps margins[] = {50, 100, 250, 500};
  const std::int64_t leverages[] = {100, 50, 20, 10};
  const Bps fee = 5;

  std::vector<RiskTier> tiers;
  tiers.reserve(4);
  for (std::size_t i = 0; i < 4; ++i) {
    RiskTier tier = MakeTier(bounds[i], leverages[i], margins[i], fee, 0);
    if (i > 0) {
      Amount next_amount = -1;
      ASSERT_EQ(RiskTierTable::ComputeNextMaintAmount(
                    tiers.back(), tier.maint_margin_bps, next_amount),
                RiskTierStatus::kOk);
      tier.maint_amount = next_amount;
    }
    tiers.push_back(tier);
  }
  EXPECT_EQ(tiers[0].maint_amount, 0);
  EXPECT_EQ(tiers[1].maint_amount, 5 * S);
  EXPECT_EQ(tiers[2].maint_amount, 5 * S + 150 * S);
  EXPECT_EQ(tiers[3].maint_amount, 155 * S + 2'500 * S);

  RiskTierTable table;
  const RiskTierValidationResult result = table.Load(tiers);
  EXPECT_EQ(result.status, RiskTierStatus::kOk);
  EXPECT_EQ(table.size(), 4u);
}

TEST(RiskTierTableTest, ComputeNextMaintAmountArithmeticAndErrors) {
  const RiskTier base = MakeTier(10'000 * S, 100, 50, 5, 3 * S);

  Amount out = -1;
  ASSERT_EQ(RiskTierTable::ComputeNextMaintAmount(base, 100, out),
            RiskTierStatus::kOk);
  EXPECT_EQ(out, 3 * S + 50 * S);

  // Floor division for negative deltas: floor(-49.995) == -50.
  const RiskTier small = MakeTier(9'999, 100, 100, 0, 0);
  ASSERT_EQ(RiskTierTable::ComputeNextMaintAmount(small, 50, out),
            RiskTierStatus::kInvalidMaintAmount);
  EXPECT_EQ(out, 3 * S + 50 * S);  // untouched on failure
  const RiskTier small_funded = MakeTier(9'999, 100, 100, 0, 100);
  ASSERT_EQ(RiskTierTable::ComputeNextMaintAmount(small_funded, 50, out),
            RiskTierStatus::kOk);
  EXPECT_EQ(out, 50);

  // Invalid margin/fee inputs.
  Amount sentinel = 12'345;
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(base, 0, sentinel),
            RiskTierStatus::kInvalidMarginOrFee);
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(base, -1, sentinel),
            RiskTierStatus::kInvalidMarginOrFee);
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(base, kBpsScale, sentinel),
            RiskTierStatus::kInvalidMarginOrFee);
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(base, kBpsScale + 1, sentinel),
            RiskTierStatus::kInvalidMarginOrFee);
  const RiskTier zero_margin = MakeTier(10'000 * S, 100, 0, 5, 0);
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(zero_margin, 100, sentinel),
            RiskTierStatus::kInvalidMarginOrFee);
  const RiskTier bad_prev_margin = MakeTier(10'000 * S, 100, kBpsScale, 5, 0);
  EXPECT_EQ(
      RiskTierTable::ComputeNextMaintAmount(bad_prev_margin, 100, sentinel),
      RiskTierStatus::kInvalidMarginOrFee);
  EXPECT_EQ(sentinel, 12'345);

  // Negative previous maint_amount is rejected.
  const RiskTier negative_prev = MakeTier(10'000 * S, 100, 50, 5, -1);
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(negative_prev, 100, out),
            RiskTierStatus::kInvalidMaintAmount);

  // Non-positive boundary is rejected.
  const RiskTier zero_boundary = MakeTier(0, 100, 50, 5, 0);
  EXPECT_NE(RiskTierTable::ComputeNextMaintAmount(zero_boundary, 100, out),
            RiskTierStatus::kOk);

  // int64 overflow of the accumulated deduction.
  const RiskTier at_max = MakeTier(10'000 * S, 100, 50, 5,
                                   std::numeric_limits<Amount>::max());
  EXPECT_EQ(RiskTierTable::ComputeNextMaintAmount(at_max, 100, sentinel),
            RiskTierStatus::kOverflow);
  EXPECT_EQ(sentinel, 12'345);
}

}  // namespace
