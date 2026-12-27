#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "margin/clearing_auditor.h"
#include "margin/insurance_adl.h"
#include "margin/settlement_cycle.h"
#include "margin/types.h"

namespace {

using margin::AccountCashLedger;
using margin::AccountId;
using margin::AccountSettlementEntry;
using margin::Amount;
using margin::AssetClass;
using margin::ClearingAuditor;
using margin::ClearingAuditReport;
using margin::CreateSettlementCycle;
using margin::DailySettlementContext;
using margin::InstrumentSpec;
using margin::InsuranceFund;
using margin::Int128;
using margin::ISettlementCycle;
using margin::kClearingScale;
using margin::LedgerStatus;
using margin::MarginMode;
using margin::PendingSettlement;
using margin::Position;
using margin::PositionLedger;
using margin::PositionStatus;
using margin::Price;
using margin::Qty;
using margin::SettlementCycleType;
using margin::SettlementResult;
using margin::SettlementStatus;
using margin::SymbolId;
using margin::TPlusOneSettlementCycle;
using margin::TPlusZeroSettlementCycle;

constexpr Amount S = kClearingScale;
constexpr SymbolId kPerpSymbol = 1;
constexpr SymbolId kFuturesSymbol = 2;
constexpr SymbolId kEquitySymbol = 3;
constexpr Price kEntry = 100 * S;

InstrumentSpec MakeDerivativeSpec(SymbolId symbol_id, AssetClass asset_class) {
  InstrumentSpec spec;
  spec.symbol_id = symbol_id;
  spec.asset_class = asset_class;
  spec.settlement_cycle = SettlementCycleType::kTPlusZero;
  spec.contract_multiplier = S;
  spec.qty_step = 1;
  spec.price_tick = 1;
  spec.maker_fee_bps = 0;
  spec.taker_fee_bps = 0;
  spec.is_linear = true;
  return spec;
}

InstrumentSpec MakeEquitySpec(SymbolId symbol_id) {
  InstrumentSpec spec;
  spec.symbol_id = symbol_id;
  spec.asset_class = AssetClass::kMarginEquity;
  spec.settlement_cycle = SettlementCycleType::kTPlusOne;
  spec.contract_multiplier = S;
  spec.qty_step = 1;
  spec.price_tick = 1;
  spec.maker_fee_bps = 0;
  spec.taker_fee_bps = 0;
  spec.is_linear = true;
  return spec;
}

void Open(PositionLedger& ledger, AccountId account, SymbolId symbol, Qty qty,
          Price entry, Amount multiplier = S,
          MarginMode mode = MarginMode::kCross) {
  const margin::FillResult result =
      ledger.ApplyFill(account, symbol, qty, entry, multiplier, mode);
  ASSERT_EQ(result.status, PositionStatus::kOk);
}

TEST(SettlementCycleTest, CreateSettlementCycleSelectsCycleByAssetClass) {
  const std::unique_ptr<ISettlementCycle> perp =
      CreateSettlementCycle(AssetClass::kPerpetual);
  ASSERT_NE(perp, nullptr);
  EXPECT_EQ(perp->Type(), SettlementCycleType::kTPlusZero);
  EXPECT_TRUE(perp->SupportsAssetClass(AssetClass::kPerpetual));
  EXPECT_TRUE(perp->SupportsAssetClass(AssetClass::kFutures));
  EXPECT_FALSE(perp->SupportsAssetClass(AssetClass::kMarginEquity));

  const std::unique_ptr<ISettlementCycle> futures =
      CreateSettlementCycle(AssetClass::kFutures);
  ASSERT_NE(futures, nullptr);
  EXPECT_EQ(futures->Type(), SettlementCycleType::kTPlusZero);
  EXPECT_TRUE(futures->SupportsAssetClass(AssetClass::kFutures));

  const std::unique_ptr<ISettlementCycle> equity =
      CreateSettlementCycle(AssetClass::kMarginEquity);
  ASSERT_NE(equity, nullptr);
  EXPECT_EQ(equity->Type(), SettlementCycleType::kTPlusOne);
  EXPECT_TRUE(equity->SupportsAssetClass(AssetClass::kMarginEquity));
  EXPECT_FALSE(equity->SupportsAssetClass(AssetClass::kPerpetual));
  EXPECT_FALSE(equity->SupportsAssetClass(AssetClass::kFutures));
}

TEST(SettlementCycleTest, TPlusZeroRejectsInvalidContexts) {
  TPlusZeroSettlementCycle cycle;
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 100 * S), LedgerStatus::kOk);

  const InstrumentSpec perp =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);
  const InstrumentSpec equity = MakeEquitySpec(kEquitySymbol);

  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &perp;
  ctx.settlement_price = 110 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  EXPECT_EQ(cycle.Type(), SettlementCycleType::kTPlusZero);
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kOk);

  ctx.spec = &equity;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status,
            SettlementStatus::kUnsupportedAssetClass);

  InstrumentSpec invalid_perp = perp;
  invalid_perp.contract_multiplier = 0;
  ctx.spec = &invalid_perp;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  InstrumentSpec non_linear = perp;
  non_linear.is_linear = false;
  ctx.spec = &non_linear;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  InstrumentSpec mismatched_cycle = perp;
  mismatched_cycle.settlement_cycle = SettlementCycleType::kTPlusOne;
  ctx.spec = &mismatched_cycle;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  ctx.spec = nullptr;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  ctx.spec = &perp;
  ctx.trading_day = 0;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status,
            SettlementStatus::kInvalidTradingDay);

  ctx.trading_day = 20261227;
  ctx.settlement_price = 0;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status,
            SettlementStatus::kMissingSettlementPrice);

  ctx.settlement_price = -1;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidPrice);

  ctx.settlement_price = 110 * S;
  ctx.cash_ledger = nullptr;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  ctx.cash_ledger = &cash;
  ctx.position_ledger = nullptr;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);
}

TEST(SettlementCycleTest, TPlusZeroBalancedMarkToMarketConservesCash) {
  const Price settlement = 110 * S;
  const Amount isolated = 50 * S;
  const InstrumentSpec spec =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);

  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  ASSERT_EQ(cash.Deposit(1, 100 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 100 * S), LedgerStatus::kOk);
  Open(positions, 1, kPerpSymbol, 10, kEntry, S, MarginMode::kIsolated);
  Open(positions, 2, kPerpSymbol, -10, kEntry, S, MarginMode::kCross);
  ASSERT_TRUE(positions.SetIsolatedMargin(1, kPerpSymbol, isolated));
  ASSERT_EQ(cash.ApplyFundingBatch({{1, -isolated}}, isolated),
            LedgerStatus::kOk);
  ASSERT_EQ(cash.AdjustDustPool(-isolated), LedgerStatus::kOk);

  const std::unordered_map<SymbolId, AssetClass> asset_classes = {
      {kPerpSymbol, AssetClass::kPerpetual}};
  ASSERT_TRUE(
      ClearingAuditor::AuditAll(cash, positions, insurance, asset_classes).ok);

  TPlusZeroSettlementCycle cycle;
  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &spec;
  ctx.settlement_price = settlement;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(result.status, SettlementStatus::kOk);
  EXPECT_EQ(result.cycle_type, SettlementCycleType::kTPlusZero);
  EXPECT_EQ(result.trading_day, 20261227u);
  EXPECT_EQ(result.symbol_id, kPerpSymbol);
  EXPECT_EQ(result.settled_positions, 2u);
  EXPECT_EQ(result.total_cash_settled, Int128{0});
  EXPECT_EQ(result.dust_residual, 0);
  ASSERT_EQ(result.entries.size(), 2u);

  const AccountSettlementEntry& long_entry = result.entries[0];
  EXPECT_EQ(long_entry.account_id, 1u);
  EXPECT_EQ(long_entry.symbol_id, kPerpSymbol);
  EXPECT_EQ(long_entry.signed_qty, 10);
  EXPECT_EQ(long_entry.cash_delta, 100 * S);
  EXPECT_EQ(long_entry.deferred_settlement_amount, 0);
  EXPECT_EQ(long_entry.old_entry_price, kEntry);
  EXPECT_EQ(long_entry.new_entry_price, settlement);

  const AccountSettlementEntry& short_entry = result.entries[1];
  EXPECT_EQ(short_entry.account_id, 2u);
  EXPECT_EQ(short_entry.symbol_id, kPerpSymbol);
  EXPECT_EQ(short_entry.signed_qty, -10);
  EXPECT_EQ(short_entry.cash_delta, -100 * S);
  EXPECT_EQ(short_entry.deferred_settlement_amount, 0);
  EXPECT_EQ(short_entry.old_entry_price, kEntry);
  EXPECT_EQ(short_entry.new_entry_price, settlement);

  EXPECT_EQ(cash.GetWalletBalance(1), 150 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 0);
  EXPECT_EQ(cash.dust_pool(), 0);

  const Position* long_position =
      positions.FindPosition(1, kPerpSymbol);
  ASSERT_NE(long_position, nullptr);
  EXPECT_EQ(long_position->entry_price, settlement);
  EXPECT_EQ(long_position->margin_mode, MarginMode::kIsolated);
  EXPECT_EQ(long_position->isolated_margin, isolated);
  EXPECT_EQ(long_position->signed_qty, 10);

  const Position* short_position =
      positions.FindPosition(2, kPerpSymbol);
  ASSERT_NE(short_position, nullptr);
  EXPECT_EQ(short_position->entry_price, settlement);
  EXPECT_EQ(short_position->margin_mode, MarginMode::kCross);
  EXPECT_EQ(short_position->signed_qty, -10);

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(cash, positions, insurance, asset_classes);
  EXPECT_TRUE(report.ok);
  EXPECT_EQ(report.cash.delta, 0);
  ASSERT_EQ(report.positions.size(), 1u);
  EXPECT_FALSE(report.positions[0].skipped);
  EXPECT_EQ(report.positions[0].delta, 0);
}

TEST(SettlementCycleTest, TPlusZeroRoundingResidualGoesToDustPool) {
  const Amount multiplier = S + 1;
  const Price settlement = kEntry + 1;
  InstrumentSpec fractional_spec =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);
  fractional_spec.contract_multiplier = multiplier;

  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  ASSERT_EQ(cash.Deposit(1, 10 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 10 * S), LedgerStatus::kOk);
  Open(positions, 1, kPerpSymbol, 1, kEntry, multiplier);
  Open(positions, 2, kPerpSymbol, -1, kEntry, multiplier);

  TPlusZeroSettlementCycle cycle;
  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &fractional_spec;
  ctx.settlement_price = settlement;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(result.status, SettlementStatus::kOk);
  ASSERT_EQ(result.entries.size(), 2u);

  // Exact legs are +1.00000001 and -1.00000001; flooring gives +1 and -2,
  // leaving a 1-unit residual credited to dust_pool.
  EXPECT_EQ(result.entries[0].account_id, 1u);
  EXPECT_EQ(result.entries[0].cash_delta, 1);
  EXPECT_EQ(result.entries[1].account_id, 2u);
  EXPECT_EQ(result.entries[1].cash_delta, -2);
  EXPECT_EQ(result.total_cash_settled, Int128{-1});
  EXPECT_NE(result.dust_residual, 0);
  EXPECT_EQ(result.dust_residual, 1);

  EXPECT_EQ(cash.GetWalletBalance(1), 10 * S + 1);
  EXPECT_EQ(cash.GetWalletBalance(2), 10 * S - 2);
  EXPECT_EQ(cash.dust_pool(), 1);
  EXPECT_EQ(positions.FindPosition(1, kPerpSymbol)->entry_price, settlement);
  EXPECT_EQ(positions.FindPosition(2, kPerpSymbol)->entry_price, settlement);

  const std::unordered_map<SymbolId, AssetClass> asset_classes = {
      {kPerpSymbol, AssetClass::kPerpetual}};
  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(cash, positions, insurance, asset_classes);
  EXPECT_TRUE(report.ok);
  EXPECT_EQ(report.cash.delta, 0);
}

TEST(SettlementCycleTest, TPlusZeroInsufficientBalanceIsAtomic) {
  const Price settlement = 110 * S;
  const InstrumentSpec spec =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);

  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 200 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 50 * S), LedgerStatus::kOk);
  Open(positions, 1, kPerpSymbol, 10, kEntry);
  Open(positions, 2, kPerpSymbol, -10, kEntry);

  TPlusZeroSettlementCycle cycle;
  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &spec;
  ctx.settlement_price = settlement;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  EXPECT_EQ(result.status, SettlementStatus::kInsufficientBalance);
  EXPECT_TRUE(result.entries.empty());
  EXPECT_EQ(result.settled_positions, 0u);
  EXPECT_EQ(result.total_cash_settled, 0);
  EXPECT_EQ(result.dust_residual, 0);

  EXPECT_EQ(cash.GetWalletBalance(1), 200 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 50 * S);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(positions.FindPosition(1, kPerpSymbol)->entry_price, kEntry);
  EXPECT_EQ(positions.FindPosition(2, kPerpSymbol)->entry_price, kEntry);

  // Funding account 2 makes the exact same settlement succeed with no prior
  // partial state left behind.
  ASSERT_EQ(cash.Deposit(2, 50 * S), LedgerStatus::kOk);
  const SettlementResult retry = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(retry.status, SettlementStatus::kOk);
  EXPECT_EQ(cash.GetWalletBalance(1), 300 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 0);
  EXPECT_EQ(positions.FindPosition(1, kPerpSymbol)->entry_price, settlement);
  EXPECT_EQ(positions.FindPosition(2, kPerpSymbol)->entry_price, settlement);
}

TEST(SettlementCycleTest, TPlusZeroMissingAccountIsAtomic) {
  const Price settlement = 110 * S;
  const InstrumentSpec spec =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);

  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(2, 500 * S), LedgerStatus::kOk);
  Open(positions, 1, kPerpSymbol, 10, kEntry);
  Open(positions, 2, kPerpSymbol, -10, kEntry);

  TPlusZeroSettlementCycle cycle;
  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &spec;
  ctx.settlement_price = settlement;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  EXPECT_EQ(result.status, SettlementStatus::kAccountNotFound);
  EXPECT_TRUE(result.entries.empty());
  EXPECT_EQ(cash.GetWalletBalance(2), 500 * S);
  EXPECT_EQ(positions.FindPosition(1, kPerpSymbol)->entry_price, kEntry);
  EXPECT_EQ(positions.FindPosition(2, kPerpSymbol)->entry_price, kEntry);
}

TEST(SettlementCycleTest, TPlusZeroEntriesAreSortedByAccountId) {
  const Price settlement = 110 * S;
  const InstrumentSpec spec =
      MakeDerivativeSpec(kFuturesSymbol, AssetClass::kFutures);

  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(2, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(7, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(10, 1000 * S), LedgerStatus::kOk);
  Open(positions, 10, kFuturesSymbol, 5, kEntry);
  Open(positions, 2, kFuturesSymbol, -10, kEntry);
  Open(positions, 7, kFuturesSymbol, 5, kEntry);
  ASSERT_EQ(positions.SumSignedQty(kFuturesSymbol), 0);

  TPlusZeroSettlementCycle cycle;
  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &spec;
  ctx.settlement_price = settlement;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(result.status, SettlementStatus::kOk);
  ASSERT_EQ(result.entries.size(), 3u);
  EXPECT_EQ(result.entries[0].account_id, 2u);
  EXPECT_EQ(result.entries[0].cash_delta, -100 * S);
  EXPECT_EQ(result.entries[1].account_id, 7u);
  EXPECT_EQ(result.entries[1].cash_delta, 50 * S);
  EXPECT_EQ(result.entries[2].account_id, 10u);
  EXPECT_EQ(result.entries[2].cash_delta, 50 * S);
  EXPECT_EQ(result.dust_residual, 0);
}

TEST(SettlementCycleTest, TPlusOneRejectsInvalidContexts) {
  TPlusOneSettlementCycle cycle;
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 100 * S), LedgerStatus::kOk);

  const InstrumentSpec equity = MakeEquitySpec(kEquitySymbol);
  const InstrumentSpec perp =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);
  const InstrumentSpec futures =
      MakeDerivativeSpec(kFuturesSymbol, AssetClass::kFutures);

  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &equity;
  ctx.settlement_price = 110 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  EXPECT_EQ(cycle.Type(), SettlementCycleType::kTPlusOne);
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kOk);

  ctx.spec = &perp;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status,
            SettlementStatus::kUnsupportedAssetClass);
  ctx.spec = &futures;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status,
            SettlementStatus::kUnsupportedAssetClass);

  InstrumentSpec invalid_equity = equity;
  invalid_equity.contract_multiplier = 0;
  ctx.spec = &invalid_equity;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  InstrumentSpec mismatched_cycle = equity;
  mismatched_cycle.settlement_cycle = SettlementCycleType::kTPlusZero;
  ctx.spec = &mismatched_cycle;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  ctx.spec = nullptr;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  ctx.spec = &equity;
  ctx.trading_day = 0;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status,
            SettlementStatus::kInvalidTradingDay);

  ctx.trading_day = 20261227;
  ctx.settlement_price = 0;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status,
            SettlementStatus::kMissingSettlementPrice);

  ctx.settlement_price = -1;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidPrice);

  ctx.settlement_price = 110 * S;
  ctx.cash_ledger = nullptr;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  ctx.cash_ledger = &cash;
  ctx.position_ledger = nullptr;
  EXPECT_EQ(cycle.EndOfDaySettle(ctx).status, SettlementStatus::kInvalidSpec);

  EXPECT_EQ(cycle.RecordPendingSettlement(0, 20261228, 1, kEquitySymbol, 10),
            SettlementStatus::kInvalidTradingDay);
  EXPECT_EQ(cycle.RecordPendingSettlement(20261228, 20261228, 1,
                                          kEquitySymbol, 10),
            SettlementStatus::kInvalidTradingDay);
  EXPECT_EQ(cycle.RecordPendingSettlement(20261228, 20261227, 1,
                                          kEquitySymbol, 10),
            SettlementStatus::kInvalidTradingDay);
  EXPECT_EQ(cycle.pending_count(), 0u);

  EXPECT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1,
                                          kEquitySymbol, 10),
            SettlementStatus::kOk);
  EXPECT_EQ(cycle.pending_count(), 1u);
  EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 10);
}

TEST(SettlementCycleTest, TPlusOneDefersThenSettlesMaturedObligations) {
  const Price entry_one = 50 * S;
  const Price entry_two = 60 * S;
  const Price settlement = 55 * S;
  const Amount obligation = 100 * S;
  const InstrumentSpec spec = MakeEquitySpec(kEquitySymbol);

  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  ASSERT_EQ(cash.Deposit(1, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 1000 * S), LedgerStatus::kOk);
  Open(positions, 1, kEquitySymbol, 10, entry_one);
  Open(positions, 2, kEquitySymbol, -10, entry_two);

  TPlusOneSettlementCycle cycle;
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1,
                                          kEquitySymbol, obligation),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 2,
                                          kEquitySymbol, -obligation),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.pending_count(), 2u);
  EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), obligation);
  EXPECT_EQ(cycle.PendingAmount(2, kEquitySymbol), -obligation);
  const PendingSettlement& first_pending = cycle.pending()[0];
  EXPECT_EQ(first_pending.account_id, 1u);
  EXPECT_EQ(first_pending.symbol_id, kEquitySymbol);
  EXPECT_EQ(first_pending.amount, obligation);
  EXPECT_EQ(first_pending.trade_day, 20261227u);
  EXPECT_EQ(first_pending.settle_day, 20261228u);

  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &spec;
  ctx.settlement_price = settlement;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult deferred = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(deferred.status, SettlementStatus::kOk);
  EXPECT_EQ(deferred.cycle_type, SettlementCycleType::kTPlusOne);
  EXPECT_EQ(deferred.symbol_id, kEquitySymbol);
  EXPECT_EQ(deferred.settled_positions, 2u);
  EXPECT_EQ(deferred.total_cash_settled, 0);
  EXPECT_EQ(deferred.dust_residual, 0);
  ASSERT_EQ(deferred.entries.size(), 2u);

  EXPECT_EQ(deferred.entries[0].account_id, 1u);
  EXPECT_EQ(deferred.entries[0].signed_qty, 10);
  EXPECT_EQ(deferred.entries[0].cash_delta, 0);
  EXPECT_EQ(deferred.entries[0].deferred_settlement_amount, obligation);
  EXPECT_EQ(deferred.entries[0].old_entry_price, entry_one);
  EXPECT_EQ(deferred.entries[0].new_entry_price, entry_one);

  EXPECT_EQ(deferred.entries[1].account_id, 2u);
  EXPECT_EQ(deferred.entries[1].signed_qty, -10);
  EXPECT_EQ(deferred.entries[1].cash_delta, 0);
  EXPECT_EQ(deferred.entries[1].deferred_settlement_amount, -obligation);
  EXPECT_EQ(deferred.entries[1].old_entry_price, entry_two);
  EXPECT_EQ(deferred.entries[1].new_entry_price, entry_two);

  EXPECT_EQ(cash.GetWalletBalance(1), 1000 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 1000 * S);
  EXPECT_EQ(cycle.pending_count(), 2u);
  EXPECT_EQ(positions.FindPosition(1, kEquitySymbol)->entry_price, entry_one);
  EXPECT_EQ(positions.FindPosition(2, kEquitySymbol)->entry_price, entry_two);

  const std::unordered_map<SymbolId, AssetClass> asset_classes = {
      {kEquitySymbol, AssetClass::kMarginEquity}};
  const ClearingAuditReport deferred_report =
      ClearingAuditor::AuditAll(cash, positions, insurance, asset_classes);
  EXPECT_TRUE(deferred_report.ok);
  ASSERT_EQ(deferred_report.positions.size(), 1u);
  EXPECT_TRUE(deferred_report.positions[0].skipped);
  EXPECT_EQ(deferred_report.cash.delta, 0);

  ctx.trading_day = 20261228;
  const SettlementResult matured = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(matured.status, SettlementStatus::kOk);
  EXPECT_EQ(matured.settled_positions, 2u);
  EXPECT_EQ(matured.total_cash_settled, 0);
  EXPECT_EQ(matured.dust_residual, 0);
  ASSERT_EQ(matured.entries.size(), 2u);
  for (const AccountSettlementEntry& entry : matured.entries) {
    EXPECT_EQ(entry.deferred_settlement_amount, 0);
  }
  EXPECT_EQ(matured.entries[0].account_id, 1u);
  EXPECT_EQ(matured.entries[0].cash_delta, obligation);
  EXPECT_EQ(matured.entries[1].account_id, 2u);
  EXPECT_EQ(matured.entries[1].cash_delta, -obligation);
  EXPECT_EQ(matured.entries[0].old_entry_price, entry_one);
  EXPECT_EQ(matured.entries[0].new_entry_price, entry_one);
  EXPECT_EQ(matured.entries[1].old_entry_price, entry_two);
  EXPECT_EQ(matured.entries[1].new_entry_price, entry_two);

  EXPECT_EQ(cash.GetWalletBalance(1), 1100 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 900 * S);
  EXPECT_EQ(cycle.pending_count(), 0u);
  EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 0);
  EXPECT_EQ(cycle.PendingAmount(2, kEquitySymbol), 0);
  EXPECT_EQ(positions.FindPosition(1, kEquitySymbol)->entry_price, entry_one);
  EXPECT_EQ(positions.FindPosition(2, kEquitySymbol)->entry_price, entry_two);

  const ClearingAuditReport matured_report =
      ClearingAuditor::AuditAll(cash, positions, insurance, asset_classes);
  EXPECT_TRUE(matured_report.ok);
  EXPECT_EQ(matured_report.cash.delta, 0);
}

TEST(SettlementCycleTest, TPlusOneRejectsUnbalancedMaturedBatch) {
  const InstrumentSpec spec = MakeEquitySpec(kEquitySymbol);
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 100 * S), LedgerStatus::kOk);
  Open(positions, 1, kEquitySymbol, 5, 50 * S);

  TPlusOneSettlementCycle cycle;
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1,
                                          kEquitySymbol, 40 * S),
            SettlementStatus::kOk);

  DailySettlementContext ctx;
  ctx.trading_day = 20261228;
  ctx.spec = &spec;
  ctx.settlement_price = 55 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  EXPECT_EQ(result.status, SettlementStatus::kInvalidSpec);
  EXPECT_TRUE(result.entries.empty());
  EXPECT_EQ(cash.GetWalletBalance(1), 100 * S);
  EXPECT_EQ(cycle.pending_count(), 1u);
  EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 40 * S);
}

TEST(SettlementCycleTest, TPlusZeroRejectsUnbalancedZeroSumPositions) {
  const InstrumentSpec spec =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 100 * S), LedgerStatus::kOk);
  Open(positions, 1, kPerpSymbol, 10, kEntry);

  TPlusZeroSettlementCycle cycle;
  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &spec;
  ctx.settlement_price = 110 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  EXPECT_EQ(result.status, SettlementStatus::kZeroSumViolation);
  EXPECT_TRUE(result.entries.empty());
  EXPECT_EQ(result.settled_positions, 0u);
  EXPECT_EQ(result.total_cash_settled, 0);
  EXPECT_EQ(result.dust_residual, 0);

  EXPECT_EQ(cash.GetWalletBalance(1), 100 * S);
  EXPECT_EQ(cash.dust_pool(), 0);
  const Position* position = positions.FindPosition(1, kPerpSymbol);
  ASSERT_NE(position, nullptr);
  EXPECT_EQ(position->entry_price, kEntry);
  EXPECT_EQ(position->signed_qty, 10);
}

TEST(SettlementCycleTest, TPlusZeroZeroDeltaIsIdempotent) {
  const InstrumentSpec spec =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 100 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 100 * S), LedgerStatus::kOk);
  Open(positions, 1, kPerpSymbol, 10, kEntry);
  Open(positions, 2, kPerpSymbol, -10, kEntry);

  TPlusZeroSettlementCycle cycle;
  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &spec;
  ctx.settlement_price = kEntry;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  for (int pass = 0; pass < 2; ++pass) {
    const SettlementResult result = cycle.EndOfDaySettle(ctx);
    ASSERT_EQ(result.status, SettlementStatus::kOk);
    EXPECT_EQ(result.settled_positions, 2u);
    EXPECT_EQ(result.total_cash_settled, 0);
    EXPECT_EQ(result.dust_residual, 0);
    ASSERT_EQ(result.entries.size(), 2u);
    for (const AccountSettlementEntry& entry : result.entries) {
      EXPECT_EQ(entry.cash_delta, 0);
      EXPECT_EQ(entry.old_entry_price, kEntry);
      EXPECT_EQ(entry.new_entry_price, kEntry);
    }
    EXPECT_EQ(cash.GetWalletBalance(1), 100 * S);
    EXPECT_EQ(cash.GetWalletBalance(2), 100 * S);
    EXPECT_EQ(cash.dust_pool(), 0);
    EXPECT_EQ(positions.FindPosition(1, kPerpSymbol)->entry_price, kEntry);
    EXPECT_EQ(positions.FindPosition(2, kPerpSymbol)->entry_price, kEntry);
  }
}

TEST(SettlementCycleTest, TPlusZeroOverflowLeavesLedgersUntouched) {
  const Qty large_qty = 1000000000000;  // 1e12
  const Price settlement = 2 * kEntry;
  InstrumentSpec narrow_spec =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);

  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 100 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 100 * S), LedgerStatus::kOk);
  Open(positions, 1, kPerpSymbol, large_qty, kEntry);
  Open(positions, 2, kPerpSymbol, -large_qty, kEntry);

  TPlusZeroSettlementCycle cycle;
  DailySettlementContext ctx;
  ctx.trading_day = 20261227;
  ctx.spec = &narrow_spec;
  ctx.settlement_price = settlement;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  // Product fits Int128 but the settled delta exceeds Amount range.
  const SettlementResult narrow_result = cycle.EndOfDaySettle(ctx);
  EXPECT_EQ(narrow_result.status, SettlementStatus::kOverflow);
  EXPECT_TRUE(narrow_result.entries.empty());
  EXPECT_EQ(cash.GetWalletBalance(1), 100 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 100 * S);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(positions.FindPosition(1, kPerpSymbol)->entry_price, kEntry);
  EXPECT_EQ(positions.FindPosition(2, kPerpSymbol)->entry_price, kEntry);

  // Intermediate Int128 product overflow with a huge contract multiplier.
  InstrumentSpec product_spec =
      MakeDerivativeSpec(kPerpSymbol, AssetClass::kPerpetual);
  product_spec.contract_multiplier = 100000000000000000LL;  // 1e17
  ctx.spec = &product_spec;
  const SettlementResult product_result = cycle.EndOfDaySettle(ctx);
  EXPECT_EQ(product_result.status, SettlementStatus::kOverflow);
  EXPECT_TRUE(product_result.entries.empty());
  EXPECT_EQ(cash.GetWalletBalance(1), 100 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 100 * S);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(positions.FindPosition(1, kPerpSymbol)->entry_price, kEntry);
  EXPECT_EQ(positions.FindPosition(2, kPerpSymbol)->entry_price, kEntry);
}

TEST(SettlementCycleTest, TPlusOneAggregatesMultiplePendingPerAccount) {
  const InstrumentSpec spec = MakeEquitySpec(kEquitySymbol);
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 1000 * S), LedgerStatus::kOk);
  Open(positions, 1, kEquitySymbol, 10, 50 * S);
  Open(positions, 2, kEquitySymbol, -10, 60 * S);

  TPlusOneSettlementCycle cycle;
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1, kEquitySymbol,
                                          100 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1, kEquitySymbol,
                                          50 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 2, kEquitySymbol,
                                          -150 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261229, 1, kEquitySymbol,
                                          30 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261229, 1, kEquitySymbol,
                                          40 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261229, 2, kEquitySymbol,
                                          -70 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.pending_count(), 6u);
  EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 220 * S);
  EXPECT_EQ(cycle.PendingAmount(2, kEquitySymbol), -220 * S);

  DailySettlementContext ctx;
  ctx.trading_day = 20261228;
  ctx.spec = &spec;
  ctx.settlement_price = 55 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult first = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(first.status, SettlementStatus::kOk);
  EXPECT_EQ(first.total_cash_settled, 0);
  EXPECT_EQ(first.dust_residual, 0);
  ASSERT_EQ(first.entries.size(), 2u);
  EXPECT_EQ(first.entries[0].account_id, 1u);
  EXPECT_EQ(first.entries[0].cash_delta, 150 * S);
  EXPECT_EQ(first.entries[0].deferred_settlement_amount, 70 * S);
  EXPECT_EQ(first.entries[1].account_id, 2u);
  EXPECT_EQ(first.entries[1].cash_delta, -150 * S);
  EXPECT_EQ(first.entries[1].deferred_settlement_amount, -70 * S);
  EXPECT_EQ(cash.GetWalletBalance(1), 1150 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 850 * S);
  EXPECT_EQ(cycle.pending_count(), 3u);
  EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 70 * S);
  EXPECT_EQ(cycle.PendingAmount(2, kEquitySymbol), -70 * S);

  ctx.trading_day = 20261229;
  const SettlementResult second = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(second.status, SettlementStatus::kOk);
  ASSERT_EQ(second.entries.size(), 2u);
  EXPECT_EQ(second.entries[0].cash_delta, 70 * S);
  EXPECT_EQ(second.entries[0].deferred_settlement_amount, 0);
  EXPECT_EQ(second.entries[1].cash_delta, -70 * S);
  EXPECT_EQ(second.entries[1].deferred_settlement_amount, 0);
  EXPECT_EQ(cash.GetWalletBalance(1), 1220 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 780 * S);
  EXPECT_EQ(cycle.pending_count(), 0u);
  EXPECT_EQ(positions.FindPosition(1, kEquitySymbol)->entry_price, 50 * S);
  EXPECT_EQ(positions.FindPosition(2, kEquitySymbol)->entry_price, 60 * S);
}

TEST(SettlementCycleTest, TPlusOneRejectsPerDayUnbalancedBatches) {
  const InstrumentSpec spec = MakeEquitySpec(kEquitySymbol);
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 1000 * S), LedgerStatus::kOk);
  Open(positions, 1, kEquitySymbol, 5, 50 * S);
  Open(positions, 2, kEquitySymbol, -5, 50 * S);

  TPlusOneSettlementCycle cycle;
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1, kEquitySymbol,
                                          100 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 2, kEquitySymbol,
                                          50 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261229, 1, kEquitySymbol,
                                          -100 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261229, 2, kEquitySymbol,
                                          -50 * S),
            SettlementStatus::kOk);

  DailySettlementContext ctx;
  ctx.trading_day = 20261229;
  ctx.spec = &spec;
  ctx.settlement_price = 55 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  // Each day is individually unbalanced even though the global sum is zero.
  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  EXPECT_EQ(result.status, SettlementStatus::kInvalidSpec);
  EXPECT_TRUE(result.entries.empty());
  EXPECT_EQ(cash.GetWalletBalance(1), 1000 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 1000 * S);
  EXPECT_EQ(cycle.pending_count(), 4u);
}

TEST(SettlementCycleTest, TPlusOneAtomicRollbackOnLedgerFailure) {
  const InstrumentSpec spec = MakeEquitySpec(kEquitySymbol);

  {
    AccountCashLedger cash;
    PositionLedger positions;
    ASSERT_EQ(cash.Deposit(1, 1000 * S), LedgerStatus::kOk);
    ASSERT_EQ(cash.Deposit(2, 10 * S), LedgerStatus::kOk);
    Open(positions, 1, kEquitySymbol, 5, 50 * S);
    Open(positions, 2, kEquitySymbol, -5, 50 * S);

    TPlusOneSettlementCycle cycle;
    ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1,
                                            kEquitySymbol, 100 * S),
              SettlementStatus::kOk);
    ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 2,
                                            kEquitySymbol, -100 * S),
              SettlementStatus::kOk);

    DailySettlementContext ctx;
    ctx.trading_day = 20261228;
    ctx.spec = &spec;
    ctx.settlement_price = 55 * S;
    ctx.cash_ledger = &cash;
    ctx.position_ledger = &positions;

    const SettlementResult result = cycle.EndOfDaySettle(ctx);
    EXPECT_EQ(result.status, SettlementStatus::kInsufficientBalance);
    EXPECT_TRUE(result.entries.empty());
    EXPECT_EQ(cash.GetWalletBalance(1), 1000 * S);
    EXPECT_EQ(cash.GetWalletBalance(2), 10 * S);
    EXPECT_EQ(cycle.pending_count(), 2u);
    EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 100 * S);
  }

  {
    AccountCashLedger cash;
    PositionLedger positions;
    ASSERT_EQ(cash.Deposit(1, 1000 * S), LedgerStatus::kOk);
    Open(positions, 1, kEquitySymbol, 5, 50 * S);

    TPlusOneSettlementCycle cycle;
    ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1,
                                            kEquitySymbol, 100 * S),
              SettlementStatus::kOk);
    ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 2,
                                            kEquitySymbol, -100 * S),
              SettlementStatus::kOk);

    DailySettlementContext ctx;
    ctx.trading_day = 20261228;
    ctx.spec = &spec;
    ctx.settlement_price = 55 * S;
    ctx.cash_ledger = &cash;
    ctx.position_ledger = &positions;

    const SettlementResult result = cycle.EndOfDaySettle(ctx);
    EXPECT_EQ(result.status, SettlementStatus::kAccountNotFound);
    EXPECT_TRUE(result.entries.empty());
    EXPECT_EQ(cash.GetWalletBalance(1), 1000 * S);
    EXPECT_EQ(cycle.pending_count(), 2u);
    EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 100 * S);
  }
}

TEST(SettlementCycleTest, TPlusOneIsolatesSymbols) {
  constexpr SymbolId kOtherSymbol = 4;
  const InstrumentSpec spec_a = MakeEquitySpec(kEquitySymbol);
  const InstrumentSpec spec_b = MakeEquitySpec(kOtherSymbol);
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 1000 * S), LedgerStatus::kOk);
  Open(positions, 1, kEquitySymbol, 10, 50 * S);
  Open(positions, 2, kEquitySymbol, -10, 50 * S);
  Open(positions, 1, kOtherSymbol, 5, 70 * S);
  Open(positions, 2, kOtherSymbol, -5, 70 * S);

  TPlusOneSettlementCycle cycle;
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1, kEquitySymbol,
                                          100 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 2, kEquitySymbol,
                                          -100 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1, kOtherSymbol,
                                          200 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 2, kOtherSymbol,
                                          -200 * S),
            SettlementStatus::kOk);

  DailySettlementContext ctx;
  ctx.trading_day = 20261228;
  ctx.spec = &spec_a;
  ctx.settlement_price = 55 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result_a = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(result_a.status, SettlementStatus::kOk);
  ASSERT_EQ(result_a.entries.size(), 2u);
  for (const AccountSettlementEntry& entry : result_a.entries) {
    EXPECT_EQ(entry.symbol_id, kEquitySymbol);
    EXPECT_EQ(entry.deferred_settlement_amount, 0);
  }
  EXPECT_EQ(cash.GetWalletBalance(1), 1100 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 900 * S);
  EXPECT_EQ(cycle.pending_count(), 2u);
  EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 0);
  EXPECT_EQ(cycle.PendingAmount(1, kOtherSymbol), 200 * S);
  EXPECT_EQ(cycle.PendingAmount(2, kOtherSymbol), -200 * S);
  for (const PendingSettlement& pending : cycle.pending()) {
    EXPECT_EQ(pending.symbol_id, kOtherSymbol);
  }

  ctx.spec = &spec_b;
  ctx.settlement_price = 75 * S;
  const SettlementResult result_b = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(result_b.status, SettlementStatus::kOk);
  ASSERT_EQ(result_b.entries.size(), 2u);
  EXPECT_EQ(result_b.entries[0].cash_delta, 200 * S);
  EXPECT_EQ(result_b.entries[1].cash_delta, -200 * S);
  EXPECT_EQ(cash.GetWalletBalance(1), 1300 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 700 * S);
  EXPECT_EQ(cycle.pending_count(), 0u);
}

TEST(SettlementCycleTest, TPlusOneReportsClosedPositionAccounts) {
  const InstrumentSpec spec = MakeEquitySpec(kEquitySymbol);
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 1000 * S), LedgerStatus::kOk);
  Open(positions, 1, kEquitySymbol, 10, 50 * S);
  Open(positions, 2, kEquitySymbol, -10, 60 * S);
  ASSERT_EQ(positions.ApplyFill(1, kEquitySymbol, -10, 55 * S, S).status,
            PositionStatus::kOk);
  ASSERT_EQ(positions.ApplyFill(2, kEquitySymbol, 10, 55 * S, S).status,
            PositionStatus::kOk);
  ASSERT_TRUE(positions.AffectedAccounts(kEquitySymbol).empty());

  TPlusOneSettlementCycle cycle;
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1, kEquitySymbol,
                                          100 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 2, kEquitySymbol,
                                          -100 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261229, 1, kEquitySymbol,
                                          40 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261229, 2, kEquitySymbol,
                                          -40 * S),
            SettlementStatus::kOk);

  DailySettlementContext ctx;
  ctx.trading_day = 20261228;
  ctx.spec = &spec;
  ctx.settlement_price = 55 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(result.status, SettlementStatus::kOk);
  EXPECT_EQ(result.total_cash_settled, 0);
  EXPECT_EQ(result.dust_residual, 0);
  ASSERT_EQ(result.entries.size(), 2u);

  EXPECT_EQ(result.entries[0].account_id, 1u);
  EXPECT_EQ(result.entries[0].signed_qty, 0);
  EXPECT_EQ(result.entries[0].old_entry_price, 0);
  EXPECT_EQ(result.entries[0].new_entry_price, 0);
  EXPECT_EQ(result.entries[0].cash_delta, 100 * S);
  EXPECT_EQ(result.entries[0].deferred_settlement_amount, 40 * S);

  EXPECT_EQ(result.entries[1].account_id, 2u);
  EXPECT_EQ(result.entries[1].signed_qty, 0);
  EXPECT_EQ(result.entries[1].old_entry_price, 0);
  EXPECT_EQ(result.entries[1].new_entry_price, 0);
  EXPECT_EQ(result.entries[1].cash_delta, -100 * S);
  EXPECT_EQ(result.entries[1].deferred_settlement_amount, -40 * S);

  EXPECT_EQ(cash.GetWalletBalance(1), 1100 * S);
  EXPECT_EQ(cash.GetWalletBalance(2), 900 * S);
  EXPECT_EQ(cycle.pending_count(), 2u);
  EXPECT_EQ(cycle.PendingAmount(1, kEquitySymbol), 40 * S);
  EXPECT_EQ(cycle.PendingAmount(2, kEquitySymbol), -40 * S);
  EXPECT_EQ(positions.FindPosition(1, kEquitySymbol), nullptr);
  EXPECT_EQ(positions.FindPosition(2, kEquitySymbol), nullptr);
}

TEST(SettlementCycleTest, TPlusOneClearsNetZeroMaturedObligations) {
  const InstrumentSpec spec = MakeEquitySpec(kEquitySymbol);
  AccountCashLedger cash;
  PositionLedger positions;
  ASSERT_EQ(cash.Deposit(1, 500 * S), LedgerStatus::kOk);

  TPlusOneSettlementCycle cycle;
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1,
                                          kEquitySymbol, 50 * S),
            SettlementStatus::kOk);
  ASSERT_EQ(cycle.RecordPendingSettlement(20261227, 20261228, 1,
                                          kEquitySymbol, -50 * S),
            SettlementStatus::kOk);

  DailySettlementContext ctx;
  ctx.trading_day = 20261228;
  ctx.spec = &spec;
  ctx.settlement_price = 100 * S;
  ctx.cash_ledger = &cash;
  ctx.position_ledger = &positions;

  const SettlementResult result = cycle.EndOfDaySettle(ctx);
  ASSERT_EQ(result.status, SettlementStatus::kOk);
  EXPECT_EQ(cycle.pending_count(), 0u);
  EXPECT_EQ(cash.GetWalletBalance(1), 500 * S);
  ASSERT_EQ(result.entries.size(), 1u);
  EXPECT_EQ(result.entries[0].account_id, 1u);
  EXPECT_EQ(result.entries[0].cash_delta, 0);
  EXPECT_EQ(result.entries[0].deferred_settlement_amount, 0);
}

}  // namespace
