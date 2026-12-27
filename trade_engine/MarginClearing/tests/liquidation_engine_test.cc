#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

#include "margin/cash_ledger.h"
#include "margin/liquidation_engine.h"
#include "margin/position_ledger.h"
#include "margin/risk_tier.h"
#include "margin/types.h"

namespace {

using margin::AccountCashLedger;
using margin::AccountId;
using margin::AccountRiskSnapshot;
using margin::Amount;
using margin::Bps;
using margin::FillResult;
using margin::kBpsScale;
using margin::kClearingScale;
using margin::LedgerStatus;
using margin::LiquidationConfig;
using margin::LiquidationEngine;
using margin::LiquidationState;
using margin::LiquidationStatus;
using margin::MarginMode;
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
constexpr Price kMark = 1'000 * S;
constexpr Qty kUnit = 1;

RiskTierTable SingleTierTable() {
  RiskTier tier;
  tier.max_notional = 1'000'000 * S;
  tier.max_leverage = 10;
  tier.maint_margin_bps = 50;  // 0.5%
  tier.close_fee_bps = 5;      // 0.05%
  tier.maint_amount = 0;
  RiskTierTable table;
  const auto result = table.Load({tier});
  EXPECT_EQ(result.status, RiskTierStatus::kOk);
  return table;
}

void Open(PositionLedger& ledger, AccountId account, SymbolId symbol, Qty qty,
          Price entry, MarginMode mode = MarginMode::kCross) {
  const FillResult result =
      ledger.ApplyFill(account, symbol, qty, entry, S, mode);
  EXPECT_EQ(result.status, PositionStatus::kOk);
}

void Fund(AccountCashLedger& cash, AccountId account, Amount amount) {
  EXPECT_EQ(cash.Deposit(account, amount), LedgerStatus::kOk);
}

std::unordered_map<SymbolId, Price> TwoMarks(Price first, Price second) {
  return {{1, first}, {2, second}};
}

std::unordered_map<SymbolId, Amount> TwoMultipliers() {
  return {{1, S}, {2, S}};
}

std::unordered_map<SymbolId, RiskTierTable> TwoTables(
    const RiskTierTable& table) {
  return {{1, table}, {2, table}};
}

std::vector<AccountId> Ids(const std::vector<AccountRiskSnapshot>& snapshots) {
  std::vector<AccountId> ids;
  ids.reserve(snapshots.size());
  for (const AccountRiskSnapshot& snapshot : snapshots) {
    ids.push_back(snapshot.account_id);
  }
  return ids;
}

}  // namespace

TEST(LiquidationEngineTest, InvertedIndexScanEvaluatesOnlyAffectedAccounts) {
  const RiskTierTable table = SingleTierTable();
  PositionLedger ledger;
  AccountCashLedger cash;

  // Account 1: healthy (equity 100S vs 5.5S required).
  Open(ledger, 1, 1, kUnit, kMark);
  Fund(cash, 1, 100 * S);
  // Account 2: warning (equity 6S -> 9167 bps).
  Open(ledger, 2, 1, kUnit, kMark);
  Fund(cash, 2, 6 * S);
  // Account 3: cancelling orders (equity 5.4S -> 10186 bps).
  Open(ledger, 3, 1, kUnit, kMark);
  Fund(cash, 3, 54 * S / 10);
  // Account 4: partial deleveraging (equity 5S -> 11000 bps).
  Open(ledger, 4, 1, kUnit, kMark);
  Fund(cash, 4, 5 * S);
  // Account 5: bankruptcy takeover (equity 4S -> 13750 bps).
  Open(ledger, 5, 1, kUnit, kMark);
  Fund(cash, 5, 4 * S);
  // Account 6: isolated warning (isolated margin 6S -> 9167 bps).
  Open(ledger, 6, 1, kUnit, kMark, MarginMode::kIsolated);
  ASSERT_TRUE(ledger.SetIsolatedMargin(6, 1, 6 * S));
  // Account 7: unrelated symbol 2, deeply underwater; must not be scanned.
  Open(ledger, 7, 2, kUnit, kMark);
  Fund(cash, 7, 4 * S);

  LiquidationEngine engine;
  ScanResult result = engine.ScanSymbol(
      1, ledger, cash, TwoMarks(kMark, kMark), TwoMultipliers(),
      TwoTables(table));

  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  EXPECT_EQ(result.accounts_evaluated, 6u);
  EXPECT_EQ(engine.distressed_account_count(), 5u);

  EXPECT_EQ(Ids(result.warning_accounts), (std::vector<AccountId>{2, 6}));
  EXPECT_EQ(Ids(result.liquidation_accounts),
            (std::vector<AccountId>{3, 4, 5}));

  const std::vector<LiquidationState> expected_states{
      LiquidationState::kCancellingOrders,
      LiquidationState::kPartialDeleveraging,
      LiquidationState::kBankruptcyTakeover};
  for (std::size_t i = 0; i < result.liquidation_accounts.size(); ++i) {
    const AccountRiskSnapshot& snapshot = result.liquidation_accounts[i];
    EXPECT_EQ(snapshot.previous_state, LiquidationState::kHealthy);
    EXPECT_EQ(snapshot.new_state, expected_states[i]);
    EXPECT_TRUE(snapshot.state_changed);
    EXPECT_GE(snapshot.worst_risk_ratio_bps, kBpsScale);
  }
  for (const AccountRiskSnapshot& snapshot : result.warning_accounts) {
    EXPECT_EQ(snapshot.previous_state, LiquidationState::kHealthy);
    EXPECT_EQ(snapshot.new_state, LiquidationState::kWarning);
    EXPECT_TRUE(snapshot.state_changed);
    EXPECT_GE(snapshot.worst_risk_ratio_bps, 8000);
    EXPECT_LT(snapshot.worst_risk_ratio_bps, kBpsScale);
  }

  // Account 1 is healthy and never enters the distressed lists.
  EXPECT_EQ(engine.GetState(1), LiquidationState::kHealthy);
  // Account 7 was never evaluated by the symbol-1 scan.
  EXPECT_EQ(engine.GetState(7), LiquidationState::kHealthy);

  // Scanning symbol 2 now touches only account 7.
  result = engine.ScanSymbol(2, ledger, cash, TwoMarks(kMark, kMark),
                             TwoMultipliers(), TwoTables(table));
  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  EXPECT_EQ(result.accounts_evaluated, 1u);
  EXPECT_TRUE(result.warning_accounts.empty());
  ASSERT_EQ(result.liquidation_accounts.size(), 1u);
  EXPECT_EQ(result.liquidation_accounts[0].account_id, 7u);
  EXPECT_EQ(result.liquidation_accounts[0].new_state,
            LiquidationState::kBankruptcyTakeover);
  EXPECT_EQ(engine.distressed_account_count(), 6u);
}

TEST(LiquidationEngineTest, CrossAccountReflectsOtherSymbolPnl) {
  const RiskTierTable table = SingleTierTable();
  PositionLedger ledger;
  AccountCashLedger cash;

  Open(ledger, 10, 1, kUnit, kMark);
  Open(ledger, 10, 2, kUnit, kMark);
  Fund(cash, 10, 100 * S);

  LiquidationEngine engine;
  ScanResult result = engine.ScanSymbol(
      1, ledger, cash, TwoMarks(kMark, kMark), TwoMultipliers(),
      TwoTables(table));
  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  EXPECT_EQ(result.accounts_evaluated, 1u);
  EXPECT_TRUE(result.warning_accounts.empty());
  EXPECT_TRUE(result.liquidation_accounts.empty());
  EXPECT_EQ(engine.GetState(10), LiquidationState::kHealthy);

  // Symbol 2 crashes 50%: its -500S uPnL drains cross available equity even
  // though only symbol 1's mark is scanned.
  result = engine.ScanSymbol(1, ledger, cash, TwoMarks(kMark, 500 * S),
                             TwoMultipliers(), TwoTables(table));
  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  EXPECT_EQ(result.accounts_evaluated, 1u);
  EXPECT_TRUE(result.warning_accounts.empty());
  ASSERT_EQ(result.liquidation_accounts.size(), 1u);
  const AccountRiskSnapshot& crash = result.liquidation_accounts[0];
  EXPECT_EQ(crash.account_id, 10u);
  EXPECT_EQ(crash.new_state, LiquidationState::kBankruptcyTakeover);
  EXPECT_TRUE(crash.state_changed);
  EXPECT_TRUE(crash.is_bankrupt);
  EXPECT_EQ(crash.worst_risk_ratio_bps, std::numeric_limits<Bps>::max());

  EXPECT_TRUE(engine.CompleteTakeover(10));
  result = engine.ScanSymbol(1, ledger, cash, TwoMarks(kMark, kMark),
                             TwoMultipliers(), TwoTables(table));
  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  EXPECT_TRUE(result.liquidation_accounts.empty());
  EXPECT_EQ(engine.GetState(10), LiquidationState::kHealthy);
}

TEST(LiquidationEngineTest, FsmNormalProgression) {
  LiquidationEngine engine;
  const LiquidationConfig& config = engine.config();
  EXPECT_EQ(config.warning_bps, 8000);
  EXPECT_EQ(config.liquidation_bps, 10000);
  EXPECT_EQ(config.partial_deleverage_bps, 11000);
  EXPECT_EQ(config.bankruptcy_bps, 12500);

  AccountRiskSnapshot snapshot =
      engine.EvaluateAccount(1, config.warning_bps - 1);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kHealthy);
  EXPECT_FALSE(snapshot.state_changed);

  snapshot = engine.EvaluateAccount(1, config.warning_bps);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kHealthy);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kWarning);
  EXPECT_TRUE(snapshot.state_changed);

  snapshot = engine.EvaluateAccount(1, config.liquidation_bps - 1);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kWarning);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kWarning);
  EXPECT_FALSE(snapshot.state_changed);

  snapshot = engine.EvaluateAccount(1, config.liquidation_bps);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kCancellingOrders);
  EXPECT_TRUE(snapshot.state_changed);

  snapshot = engine.EvaluateAccount(1, config.partial_deleverage_bps - 1);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kCancellingOrders);
  EXPECT_FALSE(snapshot.state_changed);

  snapshot = engine.EvaluateAccount(1, config.partial_deleverage_bps);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kPartialDeleveraging);
  EXPECT_TRUE(snapshot.state_changed);

  snapshot = engine.EvaluateAccount(1, config.bankruptcy_bps - 1);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kPartialDeleveraging);
  EXPECT_FALSE(snapshot.state_changed);

  snapshot = engine.EvaluateAccount(1, config.bankruptcy_bps);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kBankruptcyTakeover);
  EXPECT_TRUE(snapshot.state_changed);
  EXPECT_EQ(engine.distressed_account_count(), 1u);
}

TEST(LiquidationEngineTest, AggressiveEscalationFromCancellingOrders) {
  LiquidationEngine engine;

  // Resting order fills and worsens risk during the cancel window: jump
  // directly kCancellingOrders -> kPartialDeleveraging.
  AccountRiskSnapshot snapshot = engine.EvaluateAccount(1, 10500);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kCancellingOrders);
  EXPECT_TRUE(snapshot.state_changed);
  snapshot = engine.EvaluateAccount(1, 11500);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kCancellingOrders);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kPartialDeleveraging);
  EXPECT_TRUE(snapshot.state_changed);

  // Another fill during the cancel window jumps straight to takeover.
  snapshot = engine.EvaluateAccount(2, 10000);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kCancellingOrders);
  snapshot = engine.EvaluateAccount(2, 13000);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kCancellingOrders);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kBankruptcyTakeover);
  EXPECT_TRUE(snapshot.state_changed);

  // Bankruptcy flag takes precedence regardless of a low risk ratio.
  snapshot = engine.EvaluateAccount(3, 100, true);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kBankruptcyTakeover);
  EXPECT_TRUE(snapshot.is_bankrupt);
  EXPECT_TRUE(snapshot.state_changed);
}

TEST(LiquidationEngineTest, GapCrashJumpsStraightToBankruptcy) {
  LiquidationEngine engine;
  const AccountRiskSnapshot snapshot = engine.EvaluateAccount(4, 20000);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kHealthy);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kBankruptcyTakeover);
  EXPECT_TRUE(snapshot.state_changed);
  EXPECT_EQ(engine.GetState(4), LiquidationState::kBankruptcyTakeover);
}

TEST(LiquidationEngineTest, ReboundRecovery) {
  LiquidationEngine engine;

  // Warning -> healthy on rebound.
  EXPECT_EQ(engine.EvaluateAccount(1, 8500).new_state,
            LiquidationState::kWarning);
  AccountRiskSnapshot snapshot = engine.EvaluateAccount(1, 7000);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kWarning);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kHealthy);
  EXPECT_TRUE(snapshot.state_changed);
  EXPECT_EQ(engine.GetState(1), LiquidationState::kHealthy);
  EXPECT_EQ(engine.distressed_account_count(), 0u);

  // Cancelling orders -> warning -> healthy as risk falls.
  EXPECT_EQ(engine.EvaluateAccount(2, 10500).new_state,
            LiquidationState::kCancellingOrders);
  EXPECT_FALSE(engine.CanOpenNewOrder(2));
  snapshot = engine.EvaluateAccount(2, 9000);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kCancellingOrders);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kWarning);
  EXPECT_TRUE(snapshot.state_changed);
  snapshot = engine.EvaluateAccount(2, 7999);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kHealthy);
  EXPECT_TRUE(snapshot.state_changed);

  // Partial deleveraging sticks until risk drops below liquidation_bps.
  EXPECT_EQ(engine.EvaluateAccount(3, 11500).new_state,
            LiquidationState::kPartialDeleveraging);
  snapshot = engine.EvaluateAccount(3, 10500);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kPartialDeleveraging);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kPartialDeleveraging);
  EXPECT_FALSE(snapshot.state_changed);
  snapshot = engine.EvaluateAccount(3, 9000);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kWarning);
  EXPECT_TRUE(snapshot.state_changed);
  snapshot = engine.EvaluateAccount(3, 1000);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kHealthy);
  EXPECT_TRUE(snapshot.state_changed);
}

TEST(LiquidationEngineTest, NewOrderGating) {
  LiquidationEngine engine;
  EXPECT_TRUE(engine.CanOpenNewOrder(1));
  EXPECT_EQ(engine.EvaluateAccount(1, 8500).new_state,
            LiquidationState::kWarning);
  EXPECT_TRUE(engine.CanOpenNewOrder(1));

  EXPECT_EQ(engine.EvaluateAccount(2, 10000).new_state,
            LiquidationState::kCancellingOrders);
  EXPECT_FALSE(engine.CanOpenNewOrder(2));

  EXPECT_EQ(engine.EvaluateAccount(3, 11000).new_state,
            LiquidationState::kPartialDeleveraging);
  EXPECT_FALSE(engine.CanOpenNewOrder(3));

  EXPECT_EQ(engine.EvaluateAccount(4, 12500).new_state,
            LiquidationState::kBankruptcyTakeover);
  EXPECT_FALSE(engine.CanOpenNewOrder(4));

  EXPECT_TRUE(engine.CompleteTakeover(4));
  EXPECT_TRUE(engine.CanOpenNewOrder(4));
}

TEST(LiquidationEngineTest, TerminalBankruptcyUntilCompleteTakeover) {
  LiquidationEngine engine;
  EXPECT_EQ(engine.EvaluateAccount(7, 15000).new_state,
            LiquidationState::kBankruptcyTakeover);

  // Re-evaluating with a healthy risk ratio must not unlock the account.
  AccountRiskSnapshot snapshot = engine.EvaluateAccount(7, 100);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kBankruptcyTakeover);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kBankruptcyTakeover);
  EXPECT_FALSE(snapshot.state_changed);
  EXPECT_EQ(engine.GetState(7), LiquidationState::kBankruptcyTakeover);
  EXPECT_FALSE(engine.CanOpenNewOrder(7));

  // CompleteTakeover fails for accounts that are not in takeover.
  EXPECT_EQ(engine.EvaluateAccount(8, 8500).new_state,
            LiquidationState::kWarning);
  EXPECT_FALSE(engine.CompleteTakeover(8));
  EXPECT_EQ(engine.GetState(8), LiquidationState::kWarning);
  EXPECT_FALSE(engine.CompleteTakeover(99));

  EXPECT_TRUE(engine.CompleteTakeover(7));
  EXPECT_EQ(engine.GetState(7), LiquidationState::kHealthy);
  EXPECT_TRUE(engine.CanOpenNewOrder(7));
  EXPECT_FALSE(engine.CompleteTakeover(7));

  engine.Reset();
  EXPECT_EQ(engine.distressed_account_count(), 0u);
  EXPECT_EQ(engine.GetState(8), LiquidationState::kHealthy);
}

TEST(LiquidationEngineTest, IdempotentEvaluationAndScan) {
  LiquidationEngine engine;
  AccountRiskSnapshot snapshot = engine.EvaluateAccount(1, 8500);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kWarning);
  EXPECT_TRUE(snapshot.state_changed);
  snapshot = engine.EvaluateAccount(1, 8500);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kWarning);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kWarning);
  EXPECT_FALSE(snapshot.state_changed);
  EXPECT_EQ(engine.distressed_account_count(), 1u);

  const RiskTierTable table = SingleTierTable();
  PositionLedger ledger;
  AccountCashLedger cash;
  Open(ledger, 2, 1, kUnit, kMark);
  Fund(cash, 2, 6 * S);

  LiquidationEngine scan_engine;
  ScanResult result = scan_engine.ScanSymbol(
      1, ledger, cash, TwoMarks(kMark, kMark), TwoMultipliers(),
      TwoTables(table));
  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  ASSERT_EQ(result.accounts_evaluated, 1u);
  ASSERT_EQ(result.warning_accounts.size(), 1u);
  EXPECT_TRUE(result.warning_accounts[0].state_changed);
  EXPECT_EQ(result.warning_accounts[0].previous_state,
            LiquidationState::kHealthy);
  EXPECT_EQ(result.warning_accounts[0].new_state, LiquidationState::kWarning);

  result = scan_engine.ScanSymbol(1, ledger, cash, TwoMarks(kMark, kMark),
                                  TwoMultipliers(), TwoTables(table));
  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  ASSERT_EQ(result.accounts_evaluated, 1u);
  ASSERT_EQ(result.warning_accounts.size(), 1u);
  EXPECT_FALSE(result.warning_accounts[0].state_changed);
  EXPECT_EQ(result.warning_accounts[0].previous_state,
            LiquidationState::kWarning);
  EXPECT_EQ(result.warning_accounts[0].new_state, LiquidationState::kWarning);
  EXPECT_EQ(scan_engine.distressed_account_count(), 1u);
}

TEST(LiquidationEngineTest, InvalidConfigDoesNotMutateState) {
  LiquidationConfig zero_warning;
  zero_warning.warning_bps = 0;
  EXPECT_FALSE(zero_warning.IsValid());

  LiquidationConfig misordered;
  misordered.warning_bps = 10000;
  misordered.liquidation_bps = 9000;
  EXPECT_FALSE(misordered.IsValid());

  LiquidationConfig inverted_upper;
  inverted_upper.partial_deleverage_bps = 10500;
  inverted_upper.bankruptcy_bps = 10400;
  EXPECT_FALSE(inverted_upper.IsValid());

  EXPECT_TRUE(LiquidationConfig{}.IsValid());

  LiquidationEngine engine(zero_warning);
  EXPECT_EQ(engine.config().warning_bps, 0);
  const AccountRiskSnapshot snapshot = engine.EvaluateAccount(1, 20000);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kHealthy);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kHealthy);
  EXPECT_FALSE(snapshot.state_changed);
  EXPECT_EQ(engine.GetState(1), LiquidationState::kHealthy);
  EXPECT_EQ(engine.distressed_account_count(), 0u);

  const RiskTierTable table = SingleTierTable();
  PositionLedger ledger;
  AccountCashLedger cash;
  Open(ledger, 1, 1, kUnit, kMark);
  Fund(cash, 1, 4 * S);
  const ScanResult result = engine.ScanSymbol(
      1, ledger, cash, TwoMarks(kMark, kMark), TwoMultipliers(),
      TwoTables(table));
  EXPECT_EQ(result.status, LiquidationStatus::kInvalidConfig);
  EXPECT_EQ(result.accounts_evaluated, 0u);
  EXPECT_TRUE(result.warning_accounts.empty());
  EXPECT_TRUE(result.liquidation_accounts.empty());
  EXPECT_EQ(engine.GetState(1), LiquidationState::kHealthy);
  EXPECT_EQ(engine.distressed_account_count(), 0u);
}

TEST(LiquidationEngineTest, MissingMarketDataIsAtomic) {
  const RiskTierTable table = SingleTierTable();
  PositionLedger ledger;
  AccountCashLedger cash;

  Open(ledger, 1, 1, kUnit, kMark);
  Fund(cash, 1, 100 * S);
  Open(ledger, 2, 1, kUnit, kMark);
  Open(ledger, 2, 2, kUnit, kMark);
  Fund(cash, 2, 100 * S);

  LiquidationEngine engine;
  ASSERT_EQ(engine.EvaluateAccount(1, 8500).new_state,
            LiquidationState::kWarning);
  ASSERT_EQ(engine.distressed_account_count(), 1u);

  // Peer symbol 2 missing mark price for cross account 2.
  ScanResult result = engine.ScanSymbol(
      1, ledger, cash, {{1, kMark}}, TwoMultipliers(), TwoTables(table));
  EXPECT_EQ(result.status, LiquidationStatus::kMissingMarketData);
  EXPECT_EQ(result.accounts_evaluated, 0u);
  EXPECT_EQ(engine.GetState(1), LiquidationState::kWarning);
  EXPECT_EQ(engine.GetState(2), LiquidationState::kHealthy);
  EXPECT_EQ(engine.distressed_account_count(), 1u);

  // Missing symbol-1 mark price.
  result = engine.ScanSymbol(1, ledger, cash, {{2, kMark}},
                             TwoMultipliers(), TwoTables(table));
  EXPECT_EQ(result.status, LiquidationStatus::kMissingMarketData);

  // Missing contract multiplier for symbol 2.
  result = engine.ScanSymbol(1, ledger, cash, TwoMarks(kMark, kMark),
                             {{1, S}}, TwoTables(table));
  EXPECT_EQ(result.status, LiquidationStatus::kMissingMarketData);

  // Missing risk tier table for symbol 2.
  result = engine.ScanSymbol(1, ledger, cash, TwoMarks(kMark, kMark),
                             TwoMultipliers(), {{1, table}});
  EXPECT_EQ(result.status, LiquidationStatus::kMissingMarketData);

  // Invalid (non-positive) mark price maps to missing market data.
  result = engine.ScanSymbol(1, ledger, cash, TwoMarks(0, kMark),
                             TwoMultipliers(), TwoTables(table));
  EXPECT_EQ(result.status, LiquidationStatus::kMissingMarketData);

  EXPECT_EQ(engine.GetState(1), LiquidationState::kWarning);
  EXPECT_EQ(engine.GetState(2), LiquidationState::kHealthy);
  EXPECT_EQ(engine.distressed_account_count(), 1u);

  // Overflow during valuation surfaces as kCalculationError.
  PositionLedger huge_ledger;
  AccountCashLedger huge_cash;
  Open(huge_ledger, 9, 1, kUnit, S);
  Fund(huge_cash, 9, 100 * S);
  const Price max_price = std::numeric_limits<Price>::max();
  const Amount max_mult = std::numeric_limits<Amount>::max();
  result = engine.ScanSymbol(1, huge_ledger, huge_cash, {{1, max_price}},
                             {{1, max_mult}}, {{1, table}});
  EXPECT_EQ(result.status, LiquidationStatus::kCalculationError);
  EXPECT_EQ(engine.GetState(9), LiquidationState::kHealthy);
  EXPECT_EQ(engine.distressed_account_count(), 1u);
}

TEST(LiquidationEngineTest, CrossPortfolioRiskRatioUsesAggregateLegs) {
  const RiskTierTable table = SingleTierTable();
  PositionLedger ledger;
  AccountCashLedger cash;

  // Leg 1: qty 19 @ mark 1000S -> MM 95S, fee 9.5S, uPnL 0.
  // Leg 2: qty 10 @ mark 10S -> MM 0.5S, fee 0.05S, uPnL 0.
  // Aggregate required 105.05S against wallet 100S -> 10505 bps.
  Open(ledger, 10, 1, 19, kMark);
  Open(ledger, 10, 2, 10, 10 * S);
  Fund(cash, 10, 100 * S);

  LiquidationEngine engine;
  const ScanResult result = engine.ScanSymbol(
      1, ledger, cash, {{1, kMark}, {2, 10 * S}}, TwoMultipliers(),
      TwoTables(table));
  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  ASSERT_EQ(result.accounts_evaluated, 1u);
  EXPECT_TRUE(result.warning_accounts.empty());
  ASSERT_EQ(result.liquidation_accounts.size(), 1u);
  const AccountRiskSnapshot& snapshot = result.liquidation_accounts[0];
  EXPECT_EQ(snapshot.account_id, 10u);
  EXPECT_EQ(snapshot.worst_risk_ratio_bps, 10505);
  EXPECT_FALSE(snapshot.is_bankrupt);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kCancellingOrders);
  EXPECT_EQ(engine.GetState(10), LiquidationState::kCancellingOrders);
}

TEST(LiquidationEngineTest, MixedIsolatedAndCrossUsesWorstPosition) {
  const RiskTierTable table = SingleTierTable();
  const auto marks = TwoMarks(kMark, kMark);

  // Case 1: healthy cross + distressed isolated -> isolated state wins.
  {
    PositionLedger ledger;
    AccountCashLedger cash;
    Open(ledger, 10, 1, kUnit, kMark, MarginMode::kIsolated);
    ASSERT_TRUE(ledger.SetIsolatedMargin(10, 1, 5 * S));
    Open(ledger, 10, 2, kUnit, kMark, MarginMode::kCross);
    Fund(cash, 10, 100 * S);

    LiquidationEngine engine;
    const ScanResult result = engine.ScanSymbol(
        1, ledger, cash, marks, TwoMultipliers(), TwoTables(table));
    ASSERT_EQ(result.status, LiquidationStatus::kOk);
    ASSERT_EQ(result.accounts_evaluated, 1u);
    ASSERT_EQ(result.liquidation_accounts.size(), 1u);
    const AccountRiskSnapshot& snapshot = result.liquidation_accounts[0];
    EXPECT_EQ(snapshot.worst_risk_ratio_bps, 11000);
    EXPECT_FALSE(snapshot.is_bankrupt);
    EXPECT_EQ(snapshot.new_state, LiquidationState::kPartialDeleveraging);
  }

  // Case 2: healthy isolated + distressed cross -> cross state wins.
  {
    PositionLedger ledger;
    AccountCashLedger cash;
    Open(ledger, 11, 1, kUnit, kMark, MarginMode::kIsolated);
    ASSERT_TRUE(ledger.SetIsolatedMargin(11, 1, 100 * S));
    Open(ledger, 11, 2, kUnit, kMark, MarginMode::kCross);
    Fund(cash, 11, 5 * S);

    LiquidationEngine engine;
    const ScanResult result = engine.ScanSymbol(
        1, ledger, cash, marks, TwoMultipliers(), TwoTables(table));
    ASSERT_EQ(result.status, LiquidationStatus::kOk);
    ASSERT_EQ(result.accounts_evaluated, 1u);
    ASSERT_EQ(result.liquidation_accounts.size(), 1u);
    const AccountRiskSnapshot& snapshot = result.liquidation_accounts[0];
    EXPECT_EQ(snapshot.worst_risk_ratio_bps, 11000);
    EXPECT_FALSE(snapshot.is_bankrupt);
    EXPECT_EQ(snapshot.new_state, LiquidationState::kPartialDeleveraging);
  }
}

TEST(LiquidationEngineTest, EmptyAffectedSetReturnsOkWithZeroEvaluated) {
  const RiskTierTable table = SingleTierTable();
  PositionLedger empty_ledger;
  AccountCashLedger cash;

  LiquidationEngine engine;
  ScanResult result = engine.ScanSymbol(1, empty_ledger, cash, {},
                                        {}, {});
  EXPECT_EQ(result.status, LiquidationStatus::kOk);
  EXPECT_EQ(result.accounts_evaluated, 0u);
  EXPECT_TRUE(result.warning_accounts.empty());
  EXPECT_TRUE(result.liquidation_accounts.empty());
  EXPECT_EQ(engine.distressed_account_count(), 0u);

  // Positions on another symbol do not affect a scan of symbol 1.
  PositionLedger ledger;
  Open(ledger, 1, 2, kUnit, kMark);
  Fund(cash, 1, 4 * S);
  result = engine.ScanSymbol(1, ledger, cash, TwoMarks(kMark, kMark),
                             TwoMultipliers(), TwoTables(table));
  EXPECT_EQ(result.status, LiquidationStatus::kOk);
  EXPECT_EQ(result.accounts_evaluated, 0u);
  EXPECT_EQ(engine.distressed_account_count(), 0u);
  EXPECT_EQ(engine.GetState(1), LiquidationState::kHealthy);
}

TEST(LiquidationEngineTest, CalculationErrorAtomicityLeavesPriorAccountState) {
  const RiskTierTable table = SingleTierTable();
  PositionLedger ledger;
  AccountCashLedger cash;

  // Account 1 would transition to warning if the scan committed.
  Open(ledger, 1, 1, kUnit, kMark);
  Fund(cash, 1, 6 * S);

  // Account 2 needs symbol 2 market data; omit its mark price.
  Open(ledger, 2, 1, kUnit, kMark);
  Open(ledger, 2, 2, kUnit, kMark);
  Fund(cash, 2, 100 * S);

  LiquidationEngine engine;
  ScanResult result = engine.ScanSymbol(
      1, ledger, cash, {{1, kMark}}, TwoMultipliers(), TwoTables(table));
  EXPECT_EQ(result.status, LiquidationStatus::kMissingMarketData);
  EXPECT_EQ(result.accounts_evaluated, 0u);
  EXPECT_TRUE(result.warning_accounts.empty());
  EXPECT_TRUE(result.liquidation_accounts.empty());
  EXPECT_EQ(engine.GetState(1), LiquidationState::kHealthy);
  EXPECT_EQ(engine.GetState(2), LiquidationState::kHealthy);
  EXPECT_EQ(engine.distressed_account_count(), 0u);

  // Once market data is complete, account 1 transitions normally.
  result = engine.ScanSymbol(1, ledger, cash, TwoMarks(kMark, kMark),
                             TwoMultipliers(), TwoTables(table));
  ASSERT_EQ(result.status, LiquidationStatus::kOk);
  EXPECT_EQ(result.accounts_evaluated, 2u);
  ASSERT_EQ(result.warning_accounts.size(), 1u);
  EXPECT_EQ(result.warning_accounts[0].account_id, 1u);
  EXPECT_EQ(engine.GetState(1), LiquidationState::kWarning);
}

TEST(LiquidationEngineTest, NegativeRiskRatioYieldsHealthy) {
  LiquidationEngine engine;
  const AccountRiskSnapshot snapshot = engine.EvaluateAccount(1, -1);
  EXPECT_EQ(snapshot.previous_state, LiquidationState::kHealthy);
  EXPECT_EQ(snapshot.new_state, LiquidationState::kHealthy);
  EXPECT_FALSE(snapshot.state_changed);
  EXPECT_EQ(engine.GetState(1), LiquidationState::kHealthy);
  EXPECT_EQ(engine.distressed_account_count(), 0u);

  EXPECT_EQ(engine.EvaluateAccount(2, 8500).new_state,
            LiquidationState::kWarning);
  const AccountRiskSnapshot recovery = engine.EvaluateAccount(2, -100);
  EXPECT_EQ(recovery.previous_state, LiquidationState::kWarning);
  EXPECT_EQ(recovery.new_state, LiquidationState::kHealthy);
  EXPECT_TRUE(recovery.state_changed);
}
