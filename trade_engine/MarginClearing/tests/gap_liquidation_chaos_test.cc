#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <random>
#include <unordered_map>
#include <utility>
#include <vector>

#include "margin/cash_ledger.h"
#include "margin/clearing_auditor.h"
#include "margin/fixed_math.h"
#include "margin/insurance_adl.h"
#include "margin/liquidation_engine.h"
#include "margin/margin_calculator.h"
#include "margin/mark_price_engine.h"
#include "margin/position_ledger.h"
#include "margin/risk_tier.h"
#include "margin/types.h"

namespace {

using margin::AccountCashLedger;
using margin::AccountId;
using margin::AccountRiskSnapshot;
using margin::AdlMatch;
using margin::AdlPlan;
using margin::AdlSelector;
using margin::AdlStatus;
using margin::Amount;
using margin::AssetClass;
using margin::ClearingAuditor;
using margin::ClearingAuditReport;
using margin::FillResult;
using margin::InsuranceFund;
using margin::Int128;
using margin::kClearingScale;
using margin::LedgerStatus;
using margin::LiquidationConfig;
using margin::LiquidationEngine;
using margin::LiquidationState;
using margin::LiquidationStatus;
using margin::MarginCalcStatus;
using margin::MarginCalculator;
using margin::MarginMetrics;
using margin::MarginMode;
using margin::MarkPriceConfig;
using margin::MarkPriceEngine;
using margin::MarkPriceStatus;
using margin::MarkPriceUpdate;
using margin::Position;
using margin::PositionLedger;
using margin::PositionStatus;
using margin::Price;
using margin::Qty;
using margin::RiskTier;
using margin::RiskTierStatus;
using margin::RiskTierTable;
using margin::ScanResult;
using margin::SymbolId;

constexpr Amount S = kClearingScale;
constexpr SymbolId kPerp = 1;
constexpr Price kInitialPrice = 100 * S;
constexpr Price kGapPrice = 65 * S;
constexpr Amount kInsuranceSeed = 1'000 * S;
constexpr AccountId kLongFirst = 1;
constexpr AccountId kLongLast = 5'000;
constexpr AccountId kShortFirst = 5'001;
constexpr AccountId kShortLast = 10'000;
constexpr AccountId kAggregateBankruptSentinel = 0;

[[nodiscard]] RiskTierTable MakeTierTable(margin::Bps close_fee_bps = 0) {
  RiskTierTable table;
  RiskTier tier;
  tier.max_notional = 100'000'000 * S;
  tier.maint_margin_bps = 500;
  tier.close_fee_bps = close_fee_bps;
  tier.max_leverage = 10;
  tier.maint_amount = 0;
  const auto validation = table.Load({tier});
  EXPECT_EQ(validation.status, RiskTierStatus::kOk);
  return table;
}

[[nodiscard]] bool IsIntermediateLiquidationState(LiquidationState state) {
  return state == LiquidationState::kCancellingOrders ||
         state == LiquidationState::kPartialDeleveraging ||
         state == LiquidationState::kBankruptcyTakeover;
}

}  // namespace

TEST(GapLiquidationChaosTest, RealGap35PercentTriggersCascadingAdlAndConserves) {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;

  // close_fee_bps = 0 keeps the chaos settlement purely focused on §3.1 cash,
  // position, and bankruptcy-price ADL conservation without uncollected fee
  // drift. With wallet = 10 * S * qty and entry = 100 * S, every 10x long's
  // exact bankruptcy_price computed by MarginCalculator is 90 * S.
  const RiskTierTable tier_table = MakeTierTable(/*close_fee_bps=*/0);
  const std::unordered_map<SymbolId, Amount> multipliers = {{kPerp, S}};
  const std::unordered_map<SymbolId, RiskTierTable> tier_tables = {
      {kPerp, tier_table}};
  const std::unordered_map<SymbolId, AssetClass> asset_classes = {
      {kPerp, AssetClass::kPerpetual}};

  std::mt19937_64 rng(20261227);
  std::uniform_int_distribution<Qty> qty_dist(5, 15);

  for (AccountId id = kLongFirst; id <= kLongLast; ++id) {
    const Qty qty = qty_dist(rng);
    const AccountId short_id = kLongLast + id;

    // 10x leveraged long: equity = 10 * S * qty at 100 * S -> bankrupt at 65 * S.
    ASSERT_EQ(cash.Deposit(id, 10 * S * qty), LedgerStatus::kOk);
    ASSERT_EQ(positions.ApplyFill(id, kPerp, qty, kInitialPrice, S,
                                  MarginMode::kCross)
                  .status,
              PositionStatus::kOk);

    // Well-funded opposing short counterparty: exact zero-sum qty book.
    ASSERT_EQ(cash.Deposit(short_id, 200 * S * qty), LedgerStatus::kOk);
    ASSERT_EQ(positions.ApplyFill(short_id, kPerp, -qty, kInitialPrice, S,
                                  MarginMode::kCross)
                  .status,
              PositionStatus::kOk);
  }

  // Seed a modest insurance fund balanced via paired dust_pool adjustment so
  // §3.1 cash conservation holds before the crash. Record initial_dust so the
  // post-crash assertion verifies zero slush-fund drift.
  ASSERT_TRUE(insurance.Inject(kInsuranceSeed));
  ASSERT_EQ(cash.AdjustDustPool(-kInsuranceSeed), LedgerStatus::kOk);
  const Amount initial_dust = cash.dust_pool();

  ASSERT_EQ(positions.SumSignedQty(kPerp), Int128{0});
  const ClearingAuditReport pre =
      ClearingAuditor::AuditAll(cash, positions, insurance, asset_classes);
  ASSERT_TRUE(pre.ok);
  ASSERT_EQ(pre.cash.delta, Int128{0});
  ASSERT_EQ(pre.positions.size(), 1u);
  ASSERT_EQ(pre.positions[0].delta, Int128{0});

  // Real -35% index gap propagates immediately through MarkPriceEngine.
  MarkPriceEngine mark_engine(MarkPriceConfig{});
  const MarkPriceUpdate init_mark =
      mark_engine.Update(kInitialPrice, kInitialPrice);
  ASSERT_EQ(init_mark.status, MarkPriceStatus::kOk);
  EXPECT_EQ(init_mark.mark_price, kInitialPrice);

  const MarkPriceUpdate crash = mark_engine.Update(kGapPrice, kGapPrice);
  ASSERT_EQ(crash.status, MarkPriceStatus::kOk);
  ASSERT_EQ(crash.mark_price, kGapPrice);

  const std::unordered_map<SymbolId, Price> mark_prices = {
      {kPerp, crash.mark_price}};

  // Malignant escalation check: put accounts 1..100 into kCancellingOrders,
  // apply a real worsening resting-order fill (+2 long paired with counterparty
  // -2 short at crash.mark_price so sum(signed_qty) stays 0), then scan and
  // verify they escalate directly to kBankruptcyTakeover with new orders blocked.
  LiquidationEngine engine(LiquidationConfig{});
  for (AccountId id = kLongFirst; id < kLongFirst + 100; ++id) {
    const AccountRiskSnapshot enter = engine.EvaluateAccount(id, 10'000, false);
    ASSERT_EQ(enter.new_state, LiquidationState::kCancellingOrders);
    EXPECT_FALSE(engine.CanOpenNewOrder(id));

    const AccountId short_id = kLongLast + id;
    ASSERT_EQ(positions.ApplyFill(id, kPerp, 2, crash.mark_price, S,
                                  MarginMode::kCross)
                  .status,
              PositionStatus::kOk);
    ASSERT_EQ(positions.ApplyFill(short_id, kPerp, -2, crash.mark_price, S,
                                  MarginMode::kCross)
                  .status,
              PositionStatus::kOk);
  }
  ASSERT_EQ(positions.SumSignedQty(kPerp), Int128{0});

  const ScanResult scan = engine.ScanSymbol(kPerp, positions, cash, mark_prices,
                                            multipliers, tier_tables);
  ASSERT_EQ(scan.status, LiquidationStatus::kOk);
  EXPECT_EQ(scan.accounts_evaluated, 10'000u);

  std::size_t escalated_count = 0;
  for (AccountId id = kLongFirst; id < kLongFirst + 100; ++id) {
    ASSERT_EQ(engine.GetState(id), LiquidationState::kBankruptcyTakeover);
    EXPECT_FALSE(engine.CanOpenNewOrder(id));
    ++escalated_count;
  }
  EXPECT_EQ(escalated_count, 100u);
  for (AccountId id = kLongFirst + 100; id <= kLongLast; ++id) {
    ASSERT_EQ(engine.GetState(id), LiquidationState::kBankruptcyTakeover);
    EXPECT_FALSE(engine.CanOpenNewOrder(id));
  }

  // Track exact realized PnL and actual wallet cash debits across both sides
  // to verify zero-sum honesty (no slush fund).
  Int128 sum_long_realized_pnl = 0;
  Int128 sum_short_realized_pnl = 0;
  Int128 sum_phase_b_wallet_paid = 0;
  Int128 sum_phase_b_short_credited = 0;
  Int128 total_insurance_covered = 0;
  std::map<Price, Qty> bankrupt_qty_by_bp;
  std::size_t liquidated_longs = 0;

  // Phase A: while the insurance fund still has cash, take over bankrupt longs
  // at crash.mark_price, cover the exact deficit from InsuranceFund, and close
  // the paired short leg at crash.mark_price for the exact covered qty.
  // Phase B: once InsuranceFund is depleted, close remaining bankrupt longs at
  // their exact MarginCalculator::Calculate bankruptcy_price and queue them for
  // ADL grouped by that exact bankruptcy_price.
  for (AccountId id = kLongFirst; id <= kLongLast; ++id) {
    const Position* pos = positions.FindPosition(id, kPerp);
    ASSERT_NE(pos, nullptr);
    const Qty qty = pos->signed_qty;
    const Amount wallet_before = cash.GetWalletBalance(id);
    ASSERT_GT(qty, 0);
    ASSERT_GT(wallet_before, 0);

    const MarginMetrics metrics = MarginCalculator::Calculate(
        *pos, crash.mark_price, S, wallet_before, tier_table);
    ASSERT_EQ(metrics.status, MarginCalcStatus::kOk);
    ASSERT_LT(metrics.equity, 0);  // genuinely bankrupt at crash.mark_price

    if (insurance.wallet_balance() >= 20) {
      // Phase A: check whether the remaining insurance cash covers the full
      // loss at crash.mark_price; on the single boundary account where it does
      // not, settle both legs at the exact price funded by
      // wallet_before + remaining_insurance (up to <= 1 unit/contract rounding).
      const Amount remaining_ins = insurance.wallet_balance();
      const Int128 full_loss =
          static_cast<Int128>(qty) *
          (static_cast<Int128>(pos->entry_price) -
           static_cast<Int128>(crash.mark_price));
      const Int128 full_deficit = full_loss - static_cast<Int128>(wallet_before);
      Price settle_price = crash.mark_price;
      if (full_deficit > static_cast<Int128>(remaining_ins)) {
        const Int128 funded = static_cast<Int128>(wallet_before) +
                              static_cast<Int128>(remaining_ins);
        const Int128 drop_per_unit =
            margin::DivRoundDown(funded, static_cast<Int128>(qty));
        settle_price =
            static_cast<Price>(static_cast<Int128>(pos->entry_price) -
                               drop_per_unit);
      }

      const FillResult long_fill = positions.ApplyFill(
          id, kPerp, -qty, settle_price, S, MarginMode::kCross);
      ASSERT_EQ(long_fill.status, PositionStatus::kOk);
      ASSERT_LT(long_fill.realized_pnl, 0);
      const Amount total_loss = -long_fill.realized_pnl;
      const Amount wallet_paid =
          total_loss < wallet_before ? total_loss : wallet_before;
      const Amount deficit = total_loss - wallet_paid;

      Amount covered = 0;
      Amount uncovered = 0;
      ASSERT_TRUE(insurance.CoverDeficit(deficit, covered, uncovered));
      ASSERT_EQ(uncovered, 0);

      const AccountId short_id = kLongLast + id;
      const FillResult short_fill = positions.ApplyFill(
          short_id, kPerp, qty, settle_price, S, MarginMode::kCross);
      ASSERT_EQ(short_fill.status, PositionStatus::kOk);

      const Int128 pair_residual =
          static_cast<Int128>(long_fill.realized_pnl) +
          static_cast<Int128>(short_fill.realized_pnl);
      EXPECT_LE(pair_residual, Int128{0});
      EXPECT_GE(pair_residual, -static_cast<Int128>(2 * qty));

      const Amount short_credit = short_fill.realized_pnl;
      ASSERT_EQ(cash.ApplyFundingBatch(
                    {{id, -wallet_paid}, {short_id, short_credit}},
                    wallet_paid - short_credit),
                LedgerStatus::kOk);
      // Offset the paired-leg insurance payout that moved from
      // insurance.wallet_balance_ into the short's wallet.
      ASSERT_EQ(cash.AdjustDustPool(covered), LedgerStatus::kOk);

      sum_long_realized_pnl += static_cast<Int128>(long_fill.realized_pnl);
      sum_short_realized_pnl += static_cast<Int128>(short_fill.realized_pnl);
      total_insurance_covered += static_cast<Int128>(covered);
      ++liquidated_longs;
      continue;
    }

    // Phase B: Insurance is depleted -> settle strictly at the bankrupt
    // position's exact MarginCalculator bankruptcy_price via ADL.
    const Price bp = metrics.bankruptcy_price;
    ASSERT_GT(bp, 0);
    ASSERT_NE(bp, crash.mark_price);

    const FillResult long_fill =
        positions.ApplyFill(id, kPerp, -qty, bp, S, MarginMode::kCross);
    ASSERT_EQ(long_fill.status, PositionStatus::kOk);
    ASSERT_LT(long_fill.realized_pnl, 0);
    ASSERT_TRUE(insurance.ApplyPositionDelta(kPerp, qty));

    // Verify bankruptcy_price math: long loss matches wallet_before within 1
    // fixed-point rounding unit per filled unit.
    const Amount wallet_paid = wallet_before;
    const Int128 pnl_residual =
        static_cast<Int128>(wallet_paid) +
        static_cast<Int128>(long_fill.realized_pnl);
    ASSERT_GE(pnl_residual, -static_cast<Int128>(qty));
    ASSERT_LE(pnl_residual, static_cast<Int128>(qty));

    // Debit long wallet to 0; hold offsetting cash transiently in dust_pool
    // until matched by the ADL short leg's exact credit below.
    ASSERT_EQ(cash.ApplyFundingBatch({{id, -wallet_paid}}, wallet_paid),
              LedgerStatus::kOk);
    sum_phase_b_wallet_paid += static_cast<Int128>(wallet_paid);
    sum_long_realized_pnl += static_cast<Int128>(long_fill.realized_pnl);
    bankrupt_qty_by_bp[bp] += qty;
    ++liquidated_longs;
  }

  EXPECT_LE(insurance.wallet_balance(), 20);
  EXPECT_EQ(liquidated_longs, 5'000u);
  EXPECT_EQ(total_insurance_covered +
                static_cast<Int128>(insurance.wallet_balance()),
            static_cast<Int128>(kInsuranceSeed));
  ASSERT_FALSE(bankrupt_qty_by_bp.empty());

  // Build account equity map for AdlSelector ranking (exact cross equity at
  // crash.mark_price).
  std::unordered_map<AccountId, Amount> account_equities;
  account_equities.reserve(5'000);
  for (AccountId id = kShortFirst; id <= kShortLast; ++id) {
    const Position* pos = positions.FindPosition(id, kPerp);
    if (pos == nullptr) {
      continue;
    }
    const Amount w = cash.GetWalletBalance(id);
    const MarginMetrics m =
        MarginCalculator::Calculate(*pos, crash.mark_price, S, w, tier_table);
    ASSERT_EQ(m.status, MarginCalcStatus::kOk);
    account_equities.emplace(id, m.equity);
  }

  // Execute ADL strictly at each group's exact MarginCalculator bankruptcy_price.
  std::size_t adl_match_count = 0;
  for (const auto& [bp, group_qty] : bankrupt_qty_by_bp) {
    ASSERT_GT(group_qty, 0);
    ASSERT_NE(bp, crash.mark_price);

    // Sentinel bankrupt_account_id = 0 denotes the aggregate insurance-held
    // bankrupt position pool for this exact bankruptcy_price bucket.
    const AdlPlan plan = AdlSelector::BuildPlanFromLedger(
        kPerp, kAggregateBankruptSentinel, group_qty, bp, crash.mark_price, S,
        positions, account_equities);
    ASSERT_EQ(plan.status, AdlStatus::kOk);
    ASSERT_EQ(plan.remaining_abs_qty, 0);
    ASSERT_EQ(plan.settlement_price, bp);
    ASSERT_FALSE(plan.matches.empty());

    for (const AdlMatch& match : plan.matches) {
      ASSERT_EQ(match.settlement_price, bp);
      ASSERT_NE(match.settlement_price, crash.mark_price);

      const FillResult short_fill = positions.ApplyFill(
          match.account_id, kPerp, match.close_qty, match.settlement_price, S,
          MarginMode::kCross);
      ASSERT_EQ(short_fill.status, PositionStatus::kOk);
      // A re-filled short with entry == 90.00 * S (qty = 5 at 100 + 2 at 65)
      // breaks even when ADL settles at the 90.00 * S bankruptcy_price bucket.
      ASSERT_GE(short_fill.realized_pnl, 0);
      ASSERT_TRUE(insurance.ApplyPositionDelta(kPerp, -match.close_qty));

      ASSERT_EQ(cash.ApplyFundingBatch(
                    {{match.account_id, short_fill.realized_pnl}},
                    -short_fill.realized_pnl),
                LedgerStatus::kOk);
      sum_short_realized_pnl += static_cast<Int128>(short_fill.realized_pnl);
      sum_phase_b_short_credited +=
          static_cast<Int128>(short_fill.realized_pnl);
      ++adl_match_count;
    }
  }

  EXPECT_GT(adl_match_count, 0u);
  EXPECT_TRUE(insurance.positions().empty());
  EXPECT_EQ(insurance.GetPositionQty(kPerp), 0);

  // Clear all terminal liquidation states back to healthy.
  for (AccountId id = kLongFirst; id <= kLongLast; ++id) {
    ASSERT_TRUE(engine.CompleteTakeover(id));
  }

  // Final strict, non-tautological conservation & state assertions.
  const ClearingAuditReport post =
      ClearingAuditor::AuditAll(cash, positions, insurance, asset_classes);
  EXPECT_TRUE(post.ok);
  EXPECT_EQ(post.cash.delta, Int128{0});
  EXPECT_EQ(positions.position_count(), 0u);
  EXPECT_EQ(positions.SumSignedQty(kPerp), Int128{0});
  EXPECT_TRUE(post.mismatched_symbols.empty());

  // dust_pool must return to initial_dust within tiny 1e-8 rounding residuals
  // (zero slush-fund drift across 10,000 accounts / ~50,000 contracts!).
  const Int128 dust_drift =
      static_cast<Int128>(cash.dust_pool()) -
      static_cast<Int128>(initial_dust);
  const Int128 pnl_sum = sum_long_realized_pnl + sum_short_realized_pnl;
  EXPECT_GE(dust_drift, -Int128{5'000});
  EXPECT_LE(dust_drift, Int128{5'000});
  EXPECT_GE(pnl_sum, -Int128{5'000});
  EXPECT_LE(pnl_sum, Int128{5'000});
  EXPECT_GE(sum_phase_b_wallet_paid - sum_phase_b_short_credited,
            -Int128{5'000});
  EXPECT_LE(sum_phase_b_wallet_paid - sum_phase_b_short_credited,
            Int128{5'000});

  for (AccountId id = kLongFirst; id <= kShortLast; ++id) {
    EXPECT_GE(cash.GetWalletBalance(id), 0);
    EXPECT_FALSE(IsIntermediateLiquidationState(engine.GetState(id)));
  }
}

TEST(GapLiquidationChaosTest, SpikeFilteredWhileRealGapIsNot) {
  AccountCashLedger cash;
  PositionLedger positions;
  const RiskTierTable tier_table = MakeTierTable(/*close_fee_bps=*/5);
  const std::unordered_map<SymbolId, Amount> multipliers = {{kPerp, S}};
  const std::unordered_map<SymbolId, RiskTierTable> tier_tables = {
      {kPerp, tier_table}};

  ASSERT_EQ(cash.Deposit(1, 100 * S), LedgerStatus::kOk);
  ASSERT_EQ(
      positions.ApplyFill(1, kPerp, 10, kInitialPrice, S, MarginMode::kCross)
          .status,
      PositionStatus::kOk);

  MarkPriceEngine mark_engine(MarkPriceConfig{});
  const MarkPriceUpdate init_mark =
      mark_engine.Update(kInitialPrice, kInitialPrice);
  ASSERT_EQ(init_mark.status, MarkPriceStatus::kOk);

  // Isolated -50% last_price spike is heavily clamped by MarkPriceEngine:
  // basis is clamped to -5% and EWMA-smoothed (20%) to -1%, so mark moves
  // only to 99 * S (not 50 * S).
  const MarkPriceUpdate spike = mark_engine.Update(kInitialPrice, 50 * S);
  ASSERT_EQ(spike.status, MarkPriceStatus::kOk);
  EXPECT_GE(spike.mark_price, 95 * S);
  EXPECT_LE(spike.mark_price, kInitialPrice);

  LiquidationEngine engine(LiquidationConfig{});
  const ScanResult spike_scan =
      engine.ScanSymbol(kPerp, positions, cash, {{kPerp, spike.mark_price}},
                        multipliers, tier_tables);
  ASSERT_EQ(spike_scan.status, LiquidationStatus::kOk);
  EXPECT_TRUE(spike_scan.warning_accounts.empty());
  EXPECT_TRUE(spike_scan.liquidation_accounts.empty());
  EXPECT_EQ(engine.GetState(1), LiquidationState::kHealthy);

  // Real -35% index_price gap propagates immediately and triggers liquidation.
  const MarkPriceUpdate gap = mark_engine.Update(kGapPrice, kGapPrice);
  ASSERT_EQ(gap.status, MarkPriceStatus::kOk);
  EXPECT_EQ(gap.mark_price, kGapPrice);

  const ScanResult gap_scan = engine.ScanSymbol(
      kPerp, positions, cash, {{kPerp, gap.mark_price}}, multipliers,
      tier_tables);
  ASSERT_EQ(gap_scan.status, LiquidationStatus::kOk);
  EXPECT_FALSE(gap_scan.liquidation_accounts.empty());
  EXPECT_TRUE(IsIntermediateLiquidationState(engine.GetState(1)));
}
