#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

#include "margin/fixed_math.h"
#include "margin/margin_calculator.h"
#include "margin/position_ledger.h"
#include "margin/risk_tier.h"
#include "margin/types.h"

namespace {

using margin::AccountId;
using margin::Amount;
using margin::Bps;
using margin::Int128;
using margin::kBpsScale;
using margin::kClearingScale;
using margin::MarginCalculator;
using margin::MarginCalcStatus;
using margin::MarginMetrics;
using margin::MarginMode;
using margin::Position;
using margin::Price;
using margin::Qty;
using margin::RiskTier;
using margin::RiskTierStatus;
using margin::RiskTierTable;
using margin::RiskTierValidationResult;
using margin::SymbolId;

constexpr Amount S = kClearingScale;
constexpr Amount kInt64Max = std::numeric_limits<Amount>::max();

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

RiskTierTable SingleTierTable() {
  RiskTierTable table;
  const RiskTierValidationResult result =
      table.Load({MakeTier(1'000'000 * S, 10, 50, 5, 0)});
  EXPECT_EQ(result.status, RiskTierStatus::kOk);
  return table;
}

RiskTierTable ThreeTierTable() {
  RiskTier t0 = MakeTier(1'000 * S, 20, 50, 5, 0);
  RiskTier t1 = MakeTier(10'000 * S, 10, 100, 5, 0);
  RiskTier t2 = MakeTier(100'000 * S, 5, 250, 5, 0);

  Amount d1 = 0;
  EXPECT_EQ(
      RiskTierTable::ComputeNextMaintAmount(t0, t1.maint_margin_bps, d1),
      RiskTierStatus::kOk);
  t1.maint_amount = d1;
  Amount d2 = 0;
  EXPECT_EQ(
      RiskTierTable::ComputeNextMaintAmount(t1, t2.maint_margin_bps, d2),
      RiskTierStatus::kOk);
  t2.maint_amount = d2;
  EXPECT_EQ(t1.maint_amount, 5 * S);
  EXPECT_EQ(t2.maint_amount, 155 * S);

  RiskTierTable table;
  const RiskTierValidationResult result = table.Load({t0, t1, t2});
  EXPECT_EQ(result.status, RiskTierStatus::kOk);
  return table;
}

RiskTierTable VariableFeeTable() {
  RiskTier t0 = MakeTier(1'000 * S, 10, 50, 5, 0);
  RiskTier t1 = MakeTier(10'000 * S, 5, 100, 200, 5 * S);
  RiskTierTable table;
  const RiskTierValidationResult result = table.Load({t0, t1});
  EXPECT_EQ(result.status, RiskTierStatus::kOk);
  return table;
}

Position MakePosition(Qty qty, Price entry,
                      MarginMode mode = MarginMode::kCross,
                      Amount isolated_margin = 0, SymbolId symbol = 1,
                      AccountId account = 1) {
  Position position;
  position.account_id = account;
  position.symbol_id = symbol;
  position.margin_mode = mode;
  position.signed_qty = qty;
  position.entry_price = entry;
  position.isolated_margin = isolated_margin;
  return position;
}

Int128 NotionalAt(const Position& position, Amount multiplier, Price price) {
  const Int128 abs_qty =
      position.signed_qty > 0
          ? static_cast<Int128>(position.signed_qty)
          : -static_cast<Int128>(position.signed_qty);
  const Int128 qm = abs_qty * static_cast<Int128>(multiplier);
  return margin::DivRoundUp(qm * static_cast<Int128>(price),
                            static_cast<Int128>(S));
}

std::size_t TierIndexOf(const RiskTierTable& table, Int128 notional) {
  const RiskTier* tier = table.FindTier(notional);
  EXPECT_NE(tier, nullptr);
  return static_cast<std::size_t>(tier - table.tiers().data());
}

Int128 Abs128(Int128 value) { return value < 0 ? -value : value; }

void ExpectLiquidationBreakeven(const Position& position, Amount multiplier,
                                Amount w,
                                const RiskTierTable& table,
                                const MarginMetrics& metrics) {
  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  const Price p_liq = metrics.liquidation_price;
  const MarginMetrics at_liq =
      MarginCalculator::Calculate(position, p_liq, multiplier, w, table);
  ASSERT_EQ(at_liq.status, MarginCalcStatus::kOk);
  const Int128 required =
      static_cast<Int128>(at_liq.maint_margin) +
      static_cast<Int128>(at_liq.close_fee);
  const Int128 diff = static_cast<Int128>(at_liq.equity) - required;
  const Int128 abs_qty =
      position.signed_qty > 0
          ? static_cast<Int128>(position.signed_qty)
          : -static_cast<Int128>(position.signed_qty);
  const Int128 tolerance =
      (abs_qty * static_cast<Int128>(multiplier)) / static_cast<Int128>(S) + 4;
  EXPECT_LE(Abs128(diff), tolerance)
      << "equity=" << at_liq.equity
      << " required=" << static_cast<Amount>(required)
      << " diff=" << static_cast<Amount>(diff);
  EXPECT_GE(at_liq.risk_ratio_bps, kBpsScale);
}

void ExpectBankruptcyCoversFee(const Position& position, Amount multiplier,
                               Amount w,
                               const RiskTierTable& table,
                               const MarginMetrics& metrics) {
  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  const Price p_bk = metrics.bankruptcy_price;
  const MarginMetrics at_bk =
      MarginCalculator::Calculate(position, p_bk, multiplier, w, table);
  ASSERT_EQ(at_bk.status, MarginCalcStatus::kOk);
  EXPECT_GE(at_bk.equity, at_bk.close_fee)
      << "equity=" << at_bk.equity << " fee=" << at_bk.close_fee;
  const Int128 diff = static_cast<Int128>(at_bk.equity) -
                      static_cast<Int128>(at_bk.close_fee);
  const Int128 abs_qty =
      position.signed_qty > 0
          ? static_cast<Int128>(position.signed_qty)
          : -static_cast<Int128>(position.signed_qty);
  const Int128 tolerance =
      (abs_qty * static_cast<Int128>(multiplier)) / static_cast<Int128>(S) + 4;
  EXPECT_LE(diff, tolerance);
}

TEST(MarginCalculatorTest, HandComputedLongMetrics) {
  const RiskTierTable table = SingleTierTable();
  const Position position = MakePosition(2, 500 * S);

  const MarginMetrics metrics = MarginCalculator::Calculate(
      position, 600 * S, S, 100 * S, table);

  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(static_cast<Amount>(metrics.notional), 1'200 * S);
  EXPECT_EQ(metrics.unrealized_pnl, 200 * S);
  EXPECT_EQ(metrics.initial_margin, 120 * S);
  EXPECT_EQ(metrics.maint_margin, 6 * S);
  EXPECT_EQ(metrics.close_fee, 60'000'000);
  EXPECT_EQ(metrics.equity, 300 * S);
  EXPECT_EQ(metrics.risk_ratio_bps, 220);
  EXPECT_EQ(metrics.available_margin, 29'340'000'000);
  EXPECT_EQ(metrics.liquidation_price, 45'248'868'779);
  EXPECT_EQ(metrics.bankruptcy_price, 45'022'511'256);
  EXPECT_EQ(metrics.tier_index, 0u);
  EXPECT_EQ(metrics.liq_iterations, 1u);
  EXPECT_TRUE(metrics.liq_converged);

  // Explicit leverage override: IM = ceil(1200*S / 2).
  const MarginMetrics levered = MarginCalculator::Calculate(
      position, 600 * S, S, 100 * S, table, 2);
  ASSERT_EQ(levered.status, MarginCalcStatus::kOk);
  EXPECT_EQ(levered.initial_margin, 600 * S);
  EXPECT_EQ(levered.maint_margin, 6 * S);
  EXPECT_EQ(levered.close_fee, 60'000'000);
  EXPECT_EQ(levered.available_margin, 294 * S - 60'000'000);
  EXPECT_EQ(levered.liquidation_price, 45'248'868'779);
  EXPECT_EQ(levered.bankruptcy_price, 45'022'511'256);
}

TEST(MarginCalculatorTest, HandComputedShortMetrics) {
  const RiskTierTable table = SingleTierTable();
  const Position position = MakePosition(-2, 600 * S);

  const MarginMetrics metrics = MarginCalculator::Calculate(
      position, 500 * S, S, 1000 * S, table);

  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(static_cast<Amount>(metrics.notional), 1'000 * S);
  EXPECT_EQ(metrics.unrealized_pnl, 200 * S);
  EXPECT_EQ(metrics.initial_margin, 100 * S);
  EXPECT_EQ(metrics.maint_margin, 5 * S);
  EXPECT_EQ(metrics.close_fee, 50'000'000);
  EXPECT_EQ(metrics.equity, 1'200 * S);
  EXPECT_EQ(metrics.risk_ratio_bps, 46);
  EXPECT_EQ(metrics.available_margin, 119'450'000'000);
  EXPECT_EQ(metrics.liquidation_price, 109'398'309'298);
  EXPECT_EQ(metrics.bankruptcy_price, 109'945'027'486);
  EXPECT_EQ(metrics.tier_index, 0u);
  EXPECT_EQ(metrics.liq_iterations, 1u);
  EXPECT_TRUE(metrics.liq_converged);
}

TEST(MarginCalculatorTest, LiquidationPriceEqualsMmPlusFeeWithinRounding) {
  const RiskTierTable table = SingleTierTable();

  const Position long_pos = MakePosition(2, 500 * S);
  const MarginMetrics long_metrics =
      MarginCalculator::Calculate(long_pos, 600 * S, S, 100 * S, table);
  ExpectLiquidationBreakeven(long_pos, S, 100 * S, table, long_metrics);

  const Position short_pos = MakePosition(-2, 600 * S);
  const MarginMetrics short_metrics =
      MarginCalculator::Calculate(short_pos, 500 * S, S, 1000 * S, table);
  ExpectLiquidationBreakeven(short_pos, S, 1000 * S, table, short_metrics);
}

TEST(MarginCalculatorTest, BankruptcyPriceNeverHasNegativeEquity) {
  const RiskTierTable table = SingleTierTable();

  const Position long_pos = MakePosition(2, 500 * S);
  const MarginMetrics long_metrics =
      MarginCalculator::Calculate(long_pos, 600 * S, S, 100 * S, table);
  ExpectBankruptcyCoversFee(long_pos, S, 100 * S, table, long_metrics);
  EXPECT_LT(long_metrics.bankruptcy_price, long_metrics.liquidation_price);

  const Position short_pos = MakePosition(-2, 600 * S);
  const MarginMetrics short_metrics =
      MarginCalculator::Calculate(short_pos, 500 * S, S, 1000 * S, table);
  ExpectBankruptcyCoversFee(short_pos, S, 1000 * S, table, short_metrics);
  EXPECT_GT(short_metrics.bankruptcy_price, short_metrics.liquidation_price);
}

TEST(MarginCalculatorTest, CrossTierLongLiquidationConvergesIntoLowerTier) {
  const RiskTierTable table = ThreeTierTable();
  const Position position = MakePosition(1, 5'000 * S);

  const MarginMetrics metrics = MarginCalculator::Calculate(
      position, 5'000 * S, S, 4'010 * S, table);

  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(static_cast<Amount>(metrics.notional), 5'000 * S);
  EXPECT_EQ(metrics.unrealized_pnl, 0);
  EXPECT_EQ(metrics.initial_margin, 500 * S);
  EXPECT_EQ(metrics.maint_margin, 45 * S);
  EXPECT_EQ(metrics.close_fee, 250'000'000);
  EXPECT_EQ(metrics.equity, 4'010 * S);
  EXPECT_EQ(metrics.risk_ratio_bps, 119);
  EXPECT_EQ(metrics.liquidation_price, 99'547'511'313);
  EXPECT_EQ(metrics.bankruptcy_price, 99'049'524'763);
  EXPECT_EQ(metrics.tier_index, 0u);
  EXPECT_EQ(metrics.liq_iterations, 2u);
  EXPECT_TRUE(metrics.liq_converged);

  const Int128 notional_at_liq =
      NotionalAt(position, S, metrics.liquidation_price);
  EXPECT_EQ(TierIndexOf(table, notional_at_liq), metrics.tier_index);
  EXPECT_EQ(TierIndexOf(table, metrics.notional), 1u);

  ExpectLiquidationBreakeven(position, S, 4'010 * S, table, metrics);
  ExpectBankruptcyCoversFee(position, S, 4'010 * S, table, metrics);
}

TEST(MarginCalculatorTest, CrossTierShortLiquidationConvergesIntoHigherTier) {
  const RiskTierTable table = ThreeTierTable();
  const Position position = MakePosition(-1, 5'000 * S);

  const MarginMetrics metrics = MarginCalculator::Calculate(
      position, 5'000 * S, S, 5'200 * S, table);

  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(static_cast<Amount>(metrics.notional), 5'000 * S);
  EXPECT_EQ(metrics.equity, 5'200 * S);
  EXPECT_EQ(metrics.risk_ratio_bps, 92);
  EXPECT_EQ(metrics.liquidation_price, 1'009'751'340'809);
  EXPECT_EQ(metrics.bankruptcy_price, 1'019'490'254'872);
  EXPECT_EQ(metrics.tier_index, 2u);
  EXPECT_EQ(metrics.liq_iterations, 2u);
  EXPECT_TRUE(metrics.liq_converged);

  const Int128 notional_at_liq =
      NotionalAt(position, S, metrics.liquidation_price);
  EXPECT_EQ(TierIndexOf(table, notional_at_liq), metrics.tier_index);
  EXPECT_EQ(TierIndexOf(table, metrics.notional), 1u);

  ExpectLiquidationBreakeven(position, S, 5'200 * S, table, metrics);
  ExpectBankruptcyCoversFee(position, S, 5'200 * S, table, metrics);
}

TEST(MarginCalculatorTest, LowLeverageLongClampsPricesToZero) {
  const RiskTierTable table = SingleTierTable();
  const Position position = MakePosition(1, 1'000 * S);

  const MarginMetrics metrics = MarginCalculator::Calculate(
      position, 1'000 * S, S, 2'000 * S, table, 2);

  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(static_cast<Amount>(metrics.notional), 1'000 * S);
  EXPECT_EQ(metrics.initial_margin, 500 * S);
  EXPECT_EQ(metrics.maint_margin, 5 * S);
  EXPECT_EQ(metrics.close_fee, 50'000'000);
  EXPECT_EQ(metrics.equity, 2'000 * S);
  EXPECT_EQ(metrics.risk_ratio_bps, 28);
  EXPECT_EQ(metrics.available_margin, 199'450'000'000);
  EXPECT_EQ(metrics.liquidation_price, 0);
  EXPECT_EQ(metrics.bankruptcy_price, 0);
  EXPECT_EQ(metrics.tier_index, 0u);
  EXPECT_TRUE(metrics.liq_converged);
}

TEST(MarginCalculatorTest, ConservativeRoundingDirections) {
  const RiskTierTable table = SingleTierTable();

  // Long loss of 1/S floors to -1, long gain of 1/S floors to 0.
  const Position losing = MakePosition(1, 101);
  const MarginMetrics loss_metrics =
      MarginCalculator::Calculate(losing, 100, 1, S, table);
  ASSERT_EQ(loss_metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(static_cast<Amount>(loss_metrics.notional), 1);
  EXPECT_EQ(loss_metrics.unrealized_pnl, -1);
  EXPECT_EQ(loss_metrics.maint_margin, 0);
  EXPECT_EQ(loss_metrics.close_fee, 1);
  EXPECT_EQ(loss_metrics.equity, S - 1);
  EXPECT_EQ(loss_metrics.risk_ratio_bps, 1);
  EXPECT_EQ(loss_metrics.available_margin, S - 2);

  const Position gaining = MakePosition(1, 100);
  const MarginMetrics gain_metrics =
      MarginCalculator::Calculate(gaining, 101, 1, S, table);
  ASSERT_EQ(gain_metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(gain_metrics.unrealized_pnl, 0);
  EXPECT_EQ(gain_metrics.equity, S);
}

TEST(MarginCalculatorTest, IsolatedDeepUnderwaterUsesOnlyIsolatedMargin) {
  const RiskTierTable table = SingleTierTable();
  const Position position =
      MakePosition(1, 1'000 * S, MarginMode::kIsolated, 100 * S);

  const MarginMetrics metrics =
      MarginCalculator::CalculateIsolated(position, 500 * S, S, table);

  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(static_cast<Amount>(metrics.notional), 500 * S);
  EXPECT_EQ(metrics.unrealized_pnl, -500 * S);
  EXPECT_EQ(metrics.initial_margin, 50 * S);
  EXPECT_EQ(metrics.maint_margin, 250'000'000);
  EXPECT_EQ(metrics.close_fee, 25'000'000);
  EXPECT_EQ(metrics.equity, -400 * S);
  EXPECT_EQ(metrics.available_margin, 0);
  EXPECT_EQ(metrics.risk_ratio_bps, kInt64Max);
  EXPECT_EQ(metrics.liquidation_price, 90'497'737'557);
  EXPECT_EQ(metrics.bankruptcy_price, 90'045'022'512);
  EXPECT_TRUE(metrics.liq_converged);

  // Cross available equity must ignore isolated positions entirely, even when
  // their symbols have no mark price data at all.
  Amount available = -1;
  const margin::MarginCalcStatus status =
      MarginCalculator::ComputeCrossAvailableEquity(
          5'000 * S, position, {position}, {}, {}, {}, available);
  EXPECT_EQ(status, MarginCalcStatus::kOk);
  EXPECT_EQ(available, 5'000 * S);

  // The cross wallet is untouched by an isolated position at another symbol.
  Position other_isolated =
      MakePosition(10, 1'000 * S, MarginMode::kIsolated, 50 * S, 2);
  available = -1;
  EXPECT_EQ(MarginCalculator::ComputeCrossAvailableEquity(
                5'000 * S, MakePosition(1, 1'000 * S), {other_isolated},
                {}, {}, {}, available),
            MarginCalcStatus::kOk);
  EXPECT_EQ(available, 5'000 * S);

  // Calculate wrapper requires isolated mode and non-negative collateral.
  const MarginMetrics wrong_mode =
      MarginCalculator::CalculateIsolated(MakePosition(1, 1'000 * S), 500 * S,
                                          S, table);
  EXPECT_EQ(wrong_mode.status, MarginCalcStatus::kInvalidPosition);

  Position negative_isolated =
      MakePosition(1, 1'000 * S, MarginMode::kIsolated, -1);
  const MarginMetrics negative_margin = MarginCalculator::CalculateIsolated(
      negative_isolated, 500 * S, S, table);
  EXPECT_EQ(negative_margin.status, MarginCalcStatus::kInvalidPosition);
}

TEST(MarginCalculatorTest, ComputeCrossAvailableEquityAggregatesCrossOnly) {
  const RiskTierTable table = SingleTierTable();

  const Position target = MakePosition(1, 500 * S, MarginMode::kCross, 0, 1);
  const Position profit_cross =
      MakePosition(2, 600 * S, MarginMode::kCross, 0, 2);
  const Position loss_cross =
      MakePosition(-3, 500 * S, MarginMode::kCross, 0, 3);
  const Position ignored_isolated =
      MakePosition(5, 900 * S, MarginMode::kIsolated, 10 * S, 4);

  std::unordered_map<SymbolId, Price> mark_prices{
      {2, 700 * S},
      {3, 600 * S},
  };
  std::unordered_map<SymbolId, Amount> multipliers{
      {2, S},
      {3, S},
  };
  std::unordered_map<SymbolId, RiskTierTable> tier_tables{
      {2, table},
      {3, table},
  };

  Amount available = 0;
  const MarginCalcStatus status =
      MarginCalculator::ComputeCrossAvailableEquity(
          10'000 * S, target,
          {target, profit_cross, loss_cross, ignored_isolated}, mark_prices,
          multipliers, tier_tables, available);

  // pos A: uPnL=+200, MM=7, fee=0.7 -> +192.3
  // pos B: uPnL=-300, MM=9, fee=0.9 -> -309.9
  // net -117.6 -> 10000 - 117.6 = 9882.4
  EXPECT_EQ(status, MarginCalcStatus::kOk);
  EXPECT_EQ(available, 988'240'000'000);

  // Failure paths leave the output untouched.
  Amount sentinel = 12'345;
  std::unordered_map<SymbolId, Price> missing_mark;
  EXPECT_EQ(MarginCalculator::ComputeCrossAvailableEquity(
                10'000 * S, target, {target, profit_cross}, missing_mark,
                multipliers, tier_tables, sentinel),
            MarginCalcStatus::kInvalidPrice);
  EXPECT_EQ(sentinel, 12'345);

  std::unordered_map<SymbolId, Amount> missing_mult;
  EXPECT_EQ(MarginCalculator::ComputeCrossAvailableEquity(
                10'000 * S, target, {target, profit_cross}, mark_prices,
                missing_mult, tier_tables, sentinel),
            MarginCalcStatus::kInvalidMultiplier);
  EXPECT_EQ(sentinel, 12'345);

  std::unordered_map<SymbolId, RiskTierTable> missing_tiers;
  EXPECT_EQ(MarginCalculator::ComputeCrossAvailableEquity(
                10'000 * S, target, {target, profit_cross}, mark_prices,
                multipliers, missing_tiers, sentinel),
            MarginCalcStatus::kEmptyRiskTable);
  EXPECT_EQ(sentinel, 12'345);

  // No peer positions: W equals the wallet balance exactly.
  Amount empty_wallet = -1;
  EXPECT_EQ(MarginCalculator::ComputeCrossAvailableEquity(
                7'777 * S, target, {target}, {}, {}, {}, empty_wallet),
            MarginCalcStatus::kOk);
  EXPECT_EQ(empty_wallet, 7'777 * S);
}

TEST(MarginCalculatorTest, InvalidInputsReturnExpectedStatuses) {
  const RiskTierTable table = SingleTierTable();
  const RiskTierTable empty_table;

  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(0, 100 * S), 100 * S, S,
                                        100 * S, table)
                .status,
            MarginCalcStatus::kInvalidPosition);
  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 0), 100 * S, S,
                                        100 * S, table)
                .status,
            MarginCalcStatus::kInvalidPosition);
  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, -1 * S), 100 * S, S,
                                        100 * S, table)
                .status,
            MarginCalcStatus::kInvalidPosition);

  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 100 * S), 0, S,
                                        100 * S, table)
                .status,
            MarginCalcStatus::kInvalidPrice);
  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 100 * S), -S, S,
                                        100 * S, table)
                .status,
            MarginCalcStatus::kInvalidPrice);

  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 100 * S), 100 * S, 0,
                                        100 * S, table)
                .status,
            MarginCalcStatus::kInvalidMultiplier);
  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 100 * S), 100 * S, -S,
                                        100 * S, table)
                .status,
            MarginCalcStatus::kInvalidMultiplier);

  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 100 * S), 100 * S, S,
                                        100 * S, empty_table)
                .status,
            MarginCalcStatus::kEmptyRiskTable);

  // Leverage above the tier max or negative is rejected.
  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 100 * S), 100 * S, S,
                                        100 * S, table, 11)
                .status,
            MarginCalcStatus::kInvalidLeverage);
  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 100 * S), 100 * S, S,
                                        100 * S, table, -1)
                .status,
            MarginCalcStatus::kInvalidLeverage);
  EXPECT_EQ(MarginCalculator::Calculate(MakePosition(1, 100 * S), 100 * S, S,
                                        100 * S, table, 10)
                .status,
            MarginCalcStatus::kOk);
}

TEST(MarginCalculatorTest, Int64MinAndOverflowHandledSafely) {
  const RiskTierTable table = SingleTierTable();
  const Qty min_qty = std::numeric_limits<Qty>::min();

  // INT64_MIN magnitude stays safe and exact for a unit multiplier.
  const Position extreme_short = MakePosition(min_qty, 1);
  const MarginMetrics metrics =
      MarginCalculator::Calculate(extreme_short, 1, 1, S, table);
  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(static_cast<Amount>(metrics.notional), 92'233'720'369);
  EXPECT_EQ(metrics.unrealized_pnl, 0);
  EXPECT_EQ(metrics.initial_margin, 9'223'372'037);
  EXPECT_EQ(metrics.maint_margin, 461'168'601);
  EXPECT_EQ(metrics.close_fee, 46'116'861);
  EXPECT_EQ(metrics.equity, S);
  EXPECT_EQ(metrics.risk_ratio_bps, 50'729);

  // notional * price overflows Int128.
  const Position huge = MakePosition(std::numeric_limits<Qty>::max(),
                                     100 * S);
  EXPECT_EQ(MarginCalculator::Calculate(
                huge, std::numeric_limits<Price>::max(), S, S, table)
                .status,
            MarginCalcStatus::kOverflow);

  // Huge notional does not fit into Amount IM.
  const Position huge_notional = MakePosition(min_qty, S);
  EXPECT_EQ(MarginCalculator::Calculate(huge_notional, S, S, 0, table).status,
            MarginCalcStatus::kOverflow);

  // Equity addition overflow beyond int64.
  const Position small = MakePosition(1, S);
  EXPECT_EQ(MarginCalculator::Calculate(small, 100 * S, S, kInt64Max, table)
                .status,
            MarginCalcStatus::kOverflow);
}

TEST(MarginCalculatorTest, BankruptcyPriceReevaluatesCloseFeeTier) {
  const RiskTierTable table = VariableFeeTable();
  const Position position = MakePosition(-1, 500 * S);
  const MarginMetrics metrics = MarginCalculator::Calculate(
      position, 500 * S, S, 501 * S, table);

  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  // P_liq converges in tier 0 (995.52S <= 1000S).
  EXPECT_EQ(metrics.tier_index, 0u);
  EXPECT_TRUE(metrics.liq_converged);

  // The tier-0 fee candidate crosses into tier 1 and leaves a fee deficit.
  const Price tier0_bk = 100'049'975'012;
  EXPECT_EQ(TierIndexOf(table, NotionalAt(position, S, tier0_bk)), 1u);
  const MarginMetrics deficit_at_tier0_bk = MarginCalculator::Calculate(
      position, tier0_bk, S, 501 * S, table);
  ASSERT_EQ(deficit_at_tier0_bk.status, MarginCalcStatus::kOk);
  EXPECT_LT(deficit_at_tier0_bk.equity, deficit_at_tier0_bk.close_fee);

  // The fixed point re-solves with tier 1's 200 bps fee; the short commits
  // the conservative lower price, which covers tier 1's fee with no deficit.
  const Price tier1_bk = 98'137'254'901;
  EXPECT_EQ(metrics.bankruptcy_price, tier1_bk);
  const MarginMetrics at_bk = MarginCalculator::Calculate(
      position, metrics.bankruptcy_price, S, 501 * S, table);
  ASSERT_EQ(at_bk.status, MarginCalcStatus::kOk);
  EXPECT_GE(at_bk.equity, at_bk.close_fee);
  const Int128 tier1_fee = margin::DivRoundUp(
      NotionalAt(position, S, metrics.bankruptcy_price) * 200,
      static_cast<Int128>(kBpsScale));
  EXPECT_GE(static_cast<Int128>(at_bk.equity), tier1_fee);
}

TEST(MarginCalculatorTest, LiquidationPriceTwoCycleUsesConservativeShortPrice) {
  const RiskTierTable table = VariableFeeTable();
  const Position position = MakePosition(-1, 500 * S);
  const MarginMetrics metrics =
      MarginCalculator::Calculate(position, 500 * S, S, 506 * S, table);

  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_FALSE(metrics.liq_converged);
  EXPECT_EQ(metrics.liq_iterations, 2u);
  // Tier 0 yields 1000.497S (tier 1), tier 1 yields 981.553S (tier 0):
  // a 2-cycle, so the short commits the lower price from tier 1.
  EXPECT_EQ(metrics.liquidation_price, 98'155'339'805);
  EXPECT_EQ(metrics.tier_index, 1u);
}

TEST(MarginCalculatorTest, NegativeAvailableEquityPriceClampsAndLongDirection) {
  const RiskTierTable table = SingleTierTable();

  // Short numerator base qm*E + (W+D)*1e8 = 500S - 600S <= 0.
  const Position short_pos = MakePosition(-1, 500 * S);
  const MarginMetrics short_metrics = MarginCalculator::Calculate(
      short_pos, 500 * S, S, -600 * S, table);
  ASSERT_EQ(short_metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(short_metrics.liquidation_price, 0);
  EXPECT_EQ(short_metrics.bankruptcy_price, 0);
  EXPECT_TRUE(short_metrics.liq_converged);

  const Position long_pos = MakePosition(1, 500 * S);
  const MarginMetrics long_metrics = MarginCalculator::Calculate(
      long_pos, 500 * S, S, -600 * S, table);
  ASSERT_EQ(long_metrics.status, MarginCalcStatus::kOk);
  EXPECT_GT(long_metrics.liquidation_price, long_pos.entry_price);
  EXPECT_GT(long_metrics.bankruptcy_price, long_pos.entry_price);
  EXPECT_EQ(long_metrics.liquidation_price, 110'608'345'903);
  EXPECT_EQ(long_metrics.bankruptcy_price, 110'055'027'514);
}

TEST(MarginCalculatorTest, NegativeEquityWithZeroRequiredReturnsMaxRiskRatio) {
  RiskTierTable table;
  const RiskTierValidationResult result =
      table.Load({MakeTier(1'000'000 * S, 10, 50, 0, 0)});
  ASSERT_EQ(result.status, RiskTierStatus::kOk);

  // Tiny notional keeps floor(N * 50 / 10000) == 0 and fee == 0.
  const Position position = MakePosition(1, 100);
  const MarginMetrics metrics =
      MarginCalculator::Calculate(position, 100, 1, -1, table);
  ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
  EXPECT_EQ(metrics.maint_margin, 0);
  EXPECT_EQ(metrics.close_fee, 0);
  EXPECT_EQ(metrics.equity, -1);
  EXPECT_EQ(metrics.risk_ratio_bps, std::numeric_limits<Bps>::max());
}

TEST(MarginCalculatorTest, ComputeCrossAvailableEquitySkipsForeignAccounts) {
  const RiskTierTable table = SingleTierTable();
  const Position target =
      MakePosition(1, 500 * S, MarginMode::kCross, 0, 1, 1);
  const Position foreign_other_symbol =
      MakePosition(5, 900 * S, MarginMode::kCross, 0, 9, 2);
  const Position foreign_same_symbol =
      MakePosition(3, 700 * S, MarginMode::kCross, 0, 1, 2);

  std::unordered_map<SymbolId, Price> mark_prices{{1, 700 * S}};
  std::unordered_map<SymbolId, Amount> multipliers{{1, S}};
  std::unordered_map<SymbolId, RiskTierTable> tier_tables{{1, table}};
  Amount available = -1;
  EXPECT_EQ(MarginCalculator::ComputeCrossAvailableEquity(
                5'000 * S, target,
                {target, foreign_other_symbol, foreign_same_symbol},
                mark_prices, multipliers, tier_tables, available),
            MarginCalcStatus::kOk);
  EXPECT_EQ(available, 5'000 * S);

  const Position peer =
      MakePosition(1, 500 * S, MarginMode::kCross, 0, 2, 1);
  std::unordered_map<SymbolId, Price> peer_marks{{2, 500 * S}};
  std::unordered_map<SymbolId, Amount> peer_mults{{2, S}};
  const RiskTierTable empty_table;
  std::unordered_map<SymbolId, RiskTierTable> empty_tiers{
      {2, empty_table}};
  Amount sentinel = 42;
  EXPECT_EQ(MarginCalculator::ComputeCrossAvailableEquity(
                100 * S, target, {target, peer}, peer_marks, peer_mults,
                empty_tiers, sentinel),
            MarginCalcStatus::kEmptyRiskTable);
  EXPECT_EQ(sentinel, 42);

  std::unordered_map<SymbolId, Price> invalid_marks{{2, 0}};
  std::unordered_map<SymbolId, RiskTierTable> valid_tiers{{2, table}};
  EXPECT_EQ(MarginCalculator::ComputeCrossAvailableEquity(
                100 * S, target, {target, peer}, invalid_marks, peer_mults,
                valid_tiers, sentinel),
            MarginCalcStatus::kInvalidPrice);
  EXPECT_EQ(sentinel, 42);
}

}  // namespace
