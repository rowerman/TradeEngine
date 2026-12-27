#include <gtest/gtest.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "margin/types.h"

// Test-only fault injection: AccountCashLedger and PositionLedger expose
// immutable ledgers with no setters for arbitrary balance tampering, so the
// test TU widens access to simulate corrupted state after margin/types.h and
// standard headers are parsed. The ledger headers are not modified.
#define private public
#include "margin/cash_ledger.h"
#include "margin/clearing_auditor.h"
#include "margin/insurance_adl.h"
#include "margin/position_ledger.h"
#undef private

namespace {

using margin::AccountCashLedger;
using margin::AccountId;
using margin::Amount;
using margin::AssetClass;
using margin::CashAuditResult;
using margin::ClearingAuditor;
using margin::ClearingAuditReport;
using margin::FillResult;
using margin::InsuranceFund;
using margin::Int128;
using margin::kClearingScale;
using margin::kInt128Max;
using margin::LedgerStatus;
using margin::MarginMode;
using margin::PositionKey;
using margin::PositionLedger;
using margin::PositionStatus;
using margin::Price;
using margin::Qty;
using margin::SymbolId;
using margin::SymbolPositionAudit;

constexpr Amount S = kClearingScale;
constexpr SymbolId kPerp = 1;
constexpr SymbolId kFutures = 2;
constexpr SymbolId kIsolated = 4;
constexpr SymbolId kEquity = 5;
constexpr Price kEntry = 100 * S;

static_assert(noexcept(ClearingAuditor::AuditCash(
    *static_cast<const AccountCashLedger*>(nullptr),
    *static_cast<const PositionLedger*>(nullptr),
    *static_cast<const InsuranceFund*>(nullptr))),
    "AuditCash must remain noexcept");

void Open(PositionLedger& ledger, AccountId account, SymbolId symbol, Qty qty,
          MarginMode mode = MarginMode::kCross, Price entry = kEntry) {
  const FillResult result =
      ledger.ApplyFill(account, symbol, qty, entry, S, mode);
  ASSERT_EQ(result.status, PositionStatus::kOk);
}

struct Scenario {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  std::unordered_map<SymbolId, AssetClass> asset_classes;
};

// Balanced multi-account book:
// Deposits: 3500 S, withdrawals: 100 S, fee_pool: 40 S, interest_pool: 25 S,
// funding dust residual: 120 S, isolated margins: 80 S, insurance wallet: 25 S.
// The isolated-margin and insurance contributions are offset from dust_pool
// via the paired-leg AdjustDustPool helper, leaving dust_pool = 15 S and
// lhs == rhs == 3400 S.
Scenario MakeScenario() {
  Scenario s;
  EXPECT_EQ(s.cash.Deposit(100, 1000 * S), LedgerStatus::kOk);
  EXPECT_EQ(s.cash.Deposit(101, 2000 * S), LedgerStatus::kOk);
  EXPECT_EQ(s.cash.Deposit(102, 500 * S), LedgerStatus::kOk);
  EXPECT_EQ(s.cash.Withdraw(100, 100 * S), LedgerStatus::kOk);
  EXPECT_EQ(s.cash.ChargeFee(101, 40 * S), LedgerStatus::kOk);
  EXPECT_EQ(s.cash.CollectInterest(102, 25 * S), LedgerStatus::kOk);
  EXPECT_EQ(s.cash.ApplyFundingBatch({{100, 20 * S}, {101, -140 * S}},
                                     120 * S),
            LedgerStatus::kOk);

  EXPECT_TRUE(s.insurance.Inject(25 * S));

  Open(s.positions, 101, kPerp, 10);
  Open(s.positions, 102, kPerp, -10);
  Open(s.positions, 100, kFutures, 5, MarginMode::kCross, 50 * S);
  Open(s.positions, 101, kFutures, -5, MarginMode::kCross, 50 * S);
  Open(s.positions, 100, kIsolated, 3, MarginMode::kIsolated);
  Open(s.positions, 101, kIsolated, -2, MarginMode::kIsolated);
  EXPECT_TRUE(s.positions.SetIsolatedMargin(100, kIsolated, 50 * S));
  EXPECT_TRUE(s.positions.SetIsolatedMargin(101, kIsolated, 30 * S));
  EXPECT_TRUE(s.insurance.ApplyPositionDelta(kIsolated, -1));
  Open(s.positions, 102, kEquity, 7, MarginMode::kCross, 20 * S);

  EXPECT_EQ(s.cash.AdjustDustPool(-105 * S), LedgerStatus::kOk);

  s.asset_classes = {
      {kPerp, AssetClass::kPerpetual},
      {kFutures, AssetClass::kFutures},
      {kIsolated, AssetClass::kPerpetual},
      {kEquity, AssetClass::kMarginEquity},
  };
  return s;
}

const SymbolPositionAudit* FindAudit(
    const std::vector<SymbolPositionAudit>& audits, SymbolId symbol_id) {
  for (const SymbolPositionAudit& audit : audits) {
    if (audit.symbol_id == symbol_id) {
      return &audit;
    }
  }
  return nullptr;
}

}  // namespace

TEST(ClearingAuditorTest, EmptyLedgersPass) {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;

  const CashAuditResult cash_result =
      ClearingAuditor::AuditCash(cash, positions, insurance);
  EXPECT_TRUE(cash_result.ok);
  EXPECT_FALSE(cash_result.overflow);
  EXPECT_EQ(cash_result.sum_wallet_balances, Int128{0});
  EXPECT_EQ(cash_result.sum_isolated_margins, Int128{0});
  EXPECT_EQ(cash_result.insurance_wallet_balance, Int128{0});
  EXPECT_EQ(cash_result.fee_pool, Int128{0});
  EXPECT_EQ(cash_result.interest_pool, Int128{0});
  EXPECT_EQ(cash_result.dust_pool, Int128{0});
  EXPECT_EQ(cash_result.total_deposits, Int128{0});
  EXPECT_EQ(cash_result.total_withdrawals, Int128{0});
  EXPECT_EQ(cash_result.lhs, Int128{0});
  EXPECT_EQ(cash_result.rhs, Int128{0});
  EXPECT_EQ(cash_result.delta, Int128{0});

  const std::vector<SymbolPositionAudit> audits =
      ClearingAuditor::AuditPositions(positions, insurance);
  EXPECT_TRUE(audits.empty());

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(cash, positions, insurance);
  EXPECT_TRUE(report.ok);
  EXPECT_FALSE(report.HasMismatch());
  EXPECT_TRUE(report.cash.ok);
  EXPECT_TRUE(report.positions.empty());
  EXPECT_TRUE(report.mismatched_symbols.empty());
}

TEST(ClearingAuditorTest, RealisticMultiAccountScenarioConserves) {
  const Scenario s = MakeScenario();

  const CashAuditResult cash = ClearingAuditor::AuditCash(
      s.cash, s.positions, s.insurance);
  EXPECT_TRUE(cash.ok);
  EXPECT_FALSE(cash.overflow);
  EXPECT_EQ(cash.sum_wallet_balances, static_cast<Int128>(3215 * S));
  EXPECT_EQ(cash.sum_isolated_margins, static_cast<Int128>(80 * S));
  EXPECT_EQ(cash.insurance_wallet_balance, static_cast<Int128>(25 * S));
  EXPECT_EQ(cash.fee_pool, static_cast<Int128>(40 * S));
  EXPECT_EQ(cash.interest_pool, static_cast<Int128>(25 * S));
  EXPECT_EQ(cash.dust_pool, static_cast<Int128>(15 * S));
  EXPECT_EQ(cash.total_deposits, static_cast<Int128>(3500 * S));
  EXPECT_EQ(cash.total_withdrawals, static_cast<Int128>(100 * S));
  EXPECT_EQ(cash.lhs, static_cast<Int128>(3400 * S));
  EXPECT_EQ(cash.rhs, static_cast<Int128>(3400 * S));
  EXPECT_EQ(cash.delta, Int128{0});

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                s.asset_classes);
  EXPECT_TRUE(report.ok);
  EXPECT_FALSE(report.HasMismatch());
  EXPECT_TRUE(report.cash.ok);
  EXPECT_TRUE(report.mismatched_symbols.empty());
  ASSERT_EQ(report.positions.size(), 4u);

  // Symbols are reported in ascending order.
  EXPECT_EQ(report.positions[0].symbol_id, kPerp);
  EXPECT_EQ(report.positions[1].symbol_id, kFutures);
  EXPECT_EQ(report.positions[2].symbol_id, kIsolated);
  EXPECT_EQ(report.positions[3].symbol_id, kEquity);

  for (const SymbolPositionAudit& audit : report.positions) {
    EXPECT_TRUE(audit.ok);
    EXPECT_FALSE(audit.overflow);
    if (audit.symbol_id != kEquity) {
      EXPECT_FALSE(audit.skipped);
      EXPECT_EQ(audit.delta, Int128{0});
    }
  }

  const SymbolPositionAudit* isolated = FindAudit(report.positions, kIsolated);
  ASSERT_NE(isolated, nullptr);
  EXPECT_EQ(isolated->user_signed_qty_sum, Int128{1});
  EXPECT_EQ(isolated->insurance_signed_qty, Int128{-1});
  EXPECT_EQ(isolated->delta, Int128{0});

  const SymbolPositionAudit* equity = FindAudit(report.positions, kEquity);
  ASSERT_NE(equity, nullptr);
  EXPECT_TRUE(equity->skipped);
  EXPECT_TRUE(equity->ok);
  EXPECT_EQ(equity->asset_class, AssetClass::kMarginEquity);
  EXPECT_EQ(equity->user_signed_qty_sum, Int128{7});
  EXPECT_EQ(equity->insurance_signed_qty, Int128{0});
  EXPECT_EQ(equity->delta, Int128{0});
}

TEST(ClearingAuditorTest, DetectsWalletTamper) {
  for (const Amount delta : {Amount{1}, Amount{-1}}) {
    Scenario s = MakeScenario();
    s.cash.accounts_.at(100) += delta;

    const ClearingAuditReport report =
        ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                  s.asset_classes);
    EXPECT_FALSE(report.ok);
    EXPECT_TRUE(report.HasMismatch());
    EXPECT_FALSE(report.cash.ok);
    EXPECT_FALSE(report.cash.overflow);
    EXPECT_EQ(report.cash.delta, static_cast<Int128>(delta));
    EXPECT_EQ(report.cash.lhs - report.cash.rhs, static_cast<Int128>(delta));
    EXPECT_TRUE(report.mismatched_symbols.empty());
  }
}

TEST(ClearingAuditorTest, DetectsIsolatedMarginTamper) {
  for (const Amount delta : {Amount{1}, Amount{-1}}) {
    Scenario s = MakeScenario();
    const margin::Position* position =
        s.positions.FindPosition(100, kIsolated);
    ASSERT_NE(position, nullptr);
    const Amount next_margin = position->isolated_margin + delta;
    ASSERT_TRUE(s.positions.SetIsolatedMargin(100, kIsolated, next_margin));

    const CashAuditResult cash = ClearingAuditor::AuditCash(
        s.cash, s.positions, s.insurance);
    EXPECT_FALSE(cash.ok);
    EXPECT_FALSE(cash.overflow);
    EXPECT_EQ(cash.delta, static_cast<Int128>(delta));
    EXPECT_EQ(cash.sum_isolated_margins, static_cast<Int128>(80 * S + delta));
  }
}

TEST(ClearingAuditorTest, DetectsInsuranceWalletTamper) {
  for (const Amount delta : {Amount{1}, Amount{-1}}) {
    Scenario s = MakeScenario();
    s.insurance.wallet_balance_ += delta;

    const CashAuditResult cash = ClearingAuditor::AuditCash(
        s.cash, s.positions, s.insurance);
    EXPECT_FALSE(cash.ok);
    EXPECT_FALSE(cash.overflow);
    EXPECT_EQ(cash.delta, static_cast<Int128>(delta));
    EXPECT_EQ(cash.insurance_wallet_balance,
              static_cast<Int128>(25 * S + delta));
  }
}

TEST(ClearingAuditorTest, DetectsPoolTamper) {
  for (const Amount delta : {Amount{1}, Amount{-1}}) {
    {
      Scenario s = MakeScenario();
      s.cash.fee_pool_ += delta;
      const CashAuditResult cash = ClearingAuditor::AuditCash(
          s.cash, s.positions, s.insurance);
      EXPECT_FALSE(cash.ok);
      EXPECT_EQ(cash.delta, static_cast<Int128>(delta));
      EXPECT_EQ(cash.fee_pool, static_cast<Int128>(40 * S + delta));
    }
    {
      Scenario s = MakeScenario();
      s.cash.interest_pool_ += delta;
      const CashAuditResult cash = ClearingAuditor::AuditCash(
          s.cash, s.positions, s.insurance);
      EXPECT_FALSE(cash.ok);
      EXPECT_EQ(cash.delta, static_cast<Int128>(delta));
      EXPECT_EQ(cash.interest_pool, static_cast<Int128>(25 * S + delta));
    }
    {
      Scenario s = MakeScenario();
      s.cash.dust_pool_ += delta;
      const CashAuditResult cash = ClearingAuditor::AuditCash(
          s.cash, s.positions, s.insurance);
      EXPECT_FALSE(cash.ok);
      EXPECT_EQ(cash.delta, static_cast<Int128>(delta));
      EXPECT_EQ(cash.dust_pool, static_cast<Int128>(15 * S + delta));
    }
  }
}

TEST(ClearingAuditorTest, DetectsUserPositionQtyTamper) {
  for (const Qty delta : {Qty{1}, Qty{-1}}) {
    Scenario s = MakeScenario();
    s.positions.positions_.at(PositionKey{101, kPerp}).signed_qty += delta;

    const ClearingAuditReport report =
        ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                  s.asset_classes);
    EXPECT_FALSE(report.ok);
    EXPECT_TRUE(report.HasMismatch());
    EXPECT_TRUE(report.cash.ok);
    ASSERT_EQ(report.mismatched_symbols.size(), 1u);
    EXPECT_EQ(report.mismatched_symbols[0], kPerp);

    const SymbolPositionAudit* audit =
        FindAudit(report.positions, kPerp);
    ASSERT_NE(audit, nullptr);
    EXPECT_FALSE(audit->skipped);
    EXPECT_FALSE(audit->ok);
    EXPECT_EQ(audit->user_signed_qty_sum, static_cast<Int128>(delta));
    EXPECT_EQ(audit->delta, static_cast<Int128>(delta));
  }
}

TEST(ClearingAuditorTest, DetectsInsurancePositionQtyTamper) {
  // Existing symbol: insurance holds -1 on kIsolated; tamper by +1 / -1.
  for (const Qty delta : {Qty{1}, Qty{-1}}) {
    Scenario s = MakeScenario();
    ASSERT_TRUE(s.insurance.ApplyPositionDelta(kIsolated, delta));

    const ClearingAuditReport report =
        ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                  s.asset_classes);
    EXPECT_FALSE(report.ok);
    EXPECT_TRUE(report.HasMismatch());
    EXPECT_TRUE(report.cash.ok);
    ASSERT_EQ(report.mismatched_symbols.size(), 1u);
    EXPECT_EQ(report.mismatched_symbols[0], kIsolated);

    const SymbolPositionAudit* audit =
        FindAudit(report.positions, kIsolated);
    ASSERT_NE(audit, nullptr);
    EXPECT_FALSE(audit->ok);
    EXPECT_EQ(audit->insurance_signed_qty, static_cast<Int128>(-1 + delta));
    EXPECT_EQ(audit->delta, static_cast<Int128>(delta));
  }

  // Symbol present only in insurance_fund.positions() with no user position.
  Scenario s = MakeScenario();
  constexpr SymbolId kInsuranceOnly = 99;
  ASSERT_TRUE(s.insurance.ApplyPositionDelta(kInsuranceOnly, -4));

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                s.asset_classes);
  EXPECT_FALSE(report.ok);
  EXPECT_TRUE(report.cash.ok);
  ASSERT_EQ(report.mismatched_symbols.size(), 1u);
  EXPECT_EQ(report.mismatched_symbols[0], kInsuranceOnly);

  const SymbolPositionAudit* audit =
      FindAudit(report.positions, kInsuranceOnly);
  ASSERT_NE(audit, nullptr);
  EXPECT_FALSE(audit->ok);
  EXPECT_EQ(audit->user_signed_qty_sum, Int128{0});
  EXPECT_EQ(audit->insurance_signed_qty, Int128{-4});
  EXPECT_EQ(audit->delta, Int128{-4});

  // Tampering that symbol by +1 / -1 shifts delta exactly.
  for (const Qty delta : {Qty{1}, Qty{-1}}) {
    Scenario tampered = MakeScenario();
    ASSERT_TRUE(tampered.insurance.ApplyPositionDelta(kInsuranceOnly, -4));
    ASSERT_TRUE(tampered.insurance.ApplyPositionDelta(kInsuranceOnly, delta));
    const ClearingAuditReport tampered_report =
        ClearingAuditor::AuditAll(tampered.cash, tampered.positions,
                                  tampered.insurance, tampered.asset_classes);
    ASSERT_EQ(tampered_report.mismatched_symbols.size(), 1u);
    EXPECT_EQ(tampered_report.mismatched_symbols[0], kInsuranceOnly);
    const SymbolPositionAudit* tampered_audit =
        FindAudit(tampered_report.positions, kInsuranceOnly);
    ASSERT_NE(tampered_audit, nullptr);
    EXPECT_EQ(tampered_audit->delta, static_cast<Int128>(-4 + delta));
  }
}

TEST(ClearingAuditorTest, LocalizesOnlyOffendingSymbolsSortedAscending) {
  Scenario s = MakeScenario();
  s.positions.positions_.at(PositionKey{100, kFutures}).signed_qty += 1;
  s.positions.positions_.at(PositionKey{101, kPerp}).signed_qty -= 1;
  EXPECT_TRUE(s.insurance.ApplyPositionDelta(kIsolated, 1));

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                s.asset_classes);
  EXPECT_FALSE(report.ok);
  EXPECT_TRUE(report.cash.ok);
  ASSERT_EQ(report.mismatched_symbols.size(), 3u);
  EXPECT_EQ(report.mismatched_symbols[0], kPerp);
  EXPECT_EQ(report.mismatched_symbols[1], kFutures);
  EXPECT_EQ(report.mismatched_symbols[2], kIsolated);

  const SymbolPositionAudit* perp_audit = FindAudit(report.positions, kPerp);
  ASSERT_NE(perp_audit, nullptr);
  EXPECT_FALSE(perp_audit->ok);
  EXPECT_EQ(perp_audit->delta, Int128{-1});
  const SymbolPositionAudit* futures_audit =
      FindAudit(report.positions, kFutures);
  ASSERT_NE(futures_audit, nullptr);
  EXPECT_FALSE(futures_audit->ok);
  EXPECT_EQ(futures_audit->delta, Int128{1});
  const SymbolPositionAudit* isolated_audit =
      FindAudit(report.positions, kIsolated);
  ASSERT_NE(isolated_audit, nullptr);
  EXPECT_EQ(isolated_audit->delta, Int128{1});
  const SymbolPositionAudit* equity_audit = FindAudit(report.positions, kEquity);
  ASSERT_NE(equity_audit, nullptr);
  EXPECT_TRUE(equity_audit->ok);
}

TEST(ClearingAuditorTest, MarginEquitySymbolSkippedEvenWithNonZeroNetQty) {
  Scenario s = MakeScenario();
  // Amplify the already non-zero net qty on the margin-equity symbol.
  s.positions.positions_.at(PositionKey{102, kEquity}).signed_qty += 5;

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                s.asset_classes);
  EXPECT_TRUE(report.ok);
  EXPECT_FALSE(report.HasMismatch());
  EXPECT_TRUE(report.mismatched_symbols.empty());

  const SymbolPositionAudit* equity = FindAudit(report.positions, kEquity);
  ASSERT_NE(equity, nullptr);
  EXPECT_TRUE(equity->skipped);
  EXPECT_TRUE(equity->ok);
  EXPECT_FALSE(equity->overflow);
  EXPECT_EQ(equity->asset_class, AssetClass::kMarginEquity);
  EXPECT_EQ(equity->user_signed_qty_sum, Int128{12});
  EXPECT_EQ(equity->insurance_signed_qty, Int128{0});
  EXPECT_EQ(equity->delta, Int128{0});

  // Without an asset-class entry, the symbol defaults to derivatives and is
  // enforced as a zero-sum position.
  std::unordered_map<SymbolId, AssetClass> classes = s.asset_classes;
  classes.erase(kEquity);
  const std::vector<SymbolPositionAudit> audits =
      ClearingAuditor::AuditPositions(s.positions, s.insurance, classes);
  const SymbolPositionAudit* defaulted = FindAudit(audits, kEquity);
  ASSERT_NE(defaulted, nullptr);
  EXPECT_FALSE(defaulted->skipped);
  EXPECT_FALSE(defaulted->ok);
  EXPECT_EQ(defaulted->asset_class, AssetClass::kPerpetual);
  EXPECT_EQ(defaulted->delta, Int128{12});
}

TEST(ClearingAuditorTest, MixedAssetClassesDefaultPerpetual) {
  Scenario s = MakeScenario();
  std::unordered_map<SymbolId, AssetClass> classes;
  classes[kFutures] = AssetClass::kFutures;
  classes[kEquity] = AssetClass::kMarginEquity;
  // kPerp and kIsolated intentionally omitted -> default kPerpetual.

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance, classes);
  EXPECT_TRUE(report.ok);
  ASSERT_EQ(report.positions.size(), 4u);

  const SymbolPositionAudit* perp = FindAudit(report.positions, kPerp);
  const SymbolPositionAudit* futures = FindAudit(report.positions, kFutures);
  const SymbolPositionAudit* isolated = FindAudit(report.positions, kIsolated);
  const SymbolPositionAudit* equity = FindAudit(report.positions, kEquity);
  ASSERT_NE(perp, nullptr);
  ASSERT_NE(futures, nullptr);
  ASSERT_NE(isolated, nullptr);
  ASSERT_NE(equity, nullptr);

  EXPECT_EQ(perp->asset_class, AssetClass::kPerpetual);
  EXPECT_FALSE(perp->skipped);
  EXPECT_TRUE(perp->ok);
  EXPECT_EQ(futures->asset_class, AssetClass::kFutures);
  EXPECT_FALSE(futures->skipped);
  EXPECT_TRUE(futures->ok);
  EXPECT_EQ(isolated->asset_class, AssetClass::kPerpetual);
  EXPECT_FALSE(isolated->skipped);
  EXPECT_TRUE(isolated->ok);
  EXPECT_EQ(equity->asset_class, AssetClass::kMarginEquity);
  EXPECT_TRUE(equity->skipped);
  EXPECT_TRUE(equity->ok);
}

TEST(ClearingAuditorTest, OverflowFlagSetOnInt128Overflow) {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  // RHS = total_deposits - total_withdrawals overflows Int128 max.
  cash.total_deposits_ = kInt128Max;
  cash.total_withdrawals_ = -1;

  const CashAuditResult result =
      ClearingAuditor::AuditCash(cash, positions, insurance);
  EXPECT_TRUE(result.overflow);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(result.rhs, kInt128Max);

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(cash, positions, insurance);
  EXPECT_FALSE(report.ok);
  EXPECT_TRUE(report.cash.overflow);
  EXPECT_TRUE(report.HasMismatch());
}

TEST(ClearingAuditorTest, DetectsDeltaOverflowWithPositiveLhs) {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  // rhs = 0 - kInt128Max fits, but delta = lhs - rhs overflows.
  cash.accounts_[100] = 1;
  cash.total_deposits_ = 0;
  cash.total_withdrawals_ = kInt128Max;

  const CashAuditResult result =
      ClearingAuditor::AuditCash(cash, positions, insurance);
  EXPECT_EQ(result.lhs, Int128{1});
  EXPECT_EQ(result.rhs, -kInt128Max);
  EXPECT_EQ(result.delta, kInt128Max);
  EXPECT_TRUE(result.overflow);
  EXPECT_FALSE(result.ok);
}

TEST(ClearingAuditorTest, BalancedNegativeDustPoolPasses) {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  ASSERT_EQ(cash.Deposit(100, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.ApplyFundingBatch({{100, 100 * S}}, -100 * S),
            LedgerStatus::kOk);

  const CashAuditResult result =
      ClearingAuditor::AuditCash(cash, positions, insurance);
  EXPECT_EQ(result.sum_wallet_balances, static_cast<Int128>(1100 * S));
  EXPECT_EQ(result.dust_pool, static_cast<Int128>(-100 * S));
  EXPECT_EQ(result.lhs, static_cast<Int128>(1000 * S));
  EXPECT_EQ(result.rhs, static_cast<Int128>(1000 * S));
  EXPECT_EQ(result.delta, Int128{0});
  EXPECT_FALSE(result.overflow);
  EXPECT_TRUE(result.ok);
}

TEST(ClearingAuditorTest, MarginEquitySkippedWithNonZeroInsuranceQty) {
  Scenario s = MakeScenario();
  ASSERT_TRUE(s.insurance.ApplyPositionDelta(kEquity, 3));

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                s.asset_classes);
  EXPECT_TRUE(report.ok);
  EXPECT_TRUE(report.mismatched_symbols.empty());

  const SymbolPositionAudit* equity = FindAudit(report.positions, kEquity);
  ASSERT_NE(equity, nullptr);
  EXPECT_TRUE(equity->skipped);
  EXPECT_TRUE(equity->ok);
  EXPECT_EQ(equity->asset_class, AssetClass::kMarginEquity);
  EXPECT_EQ(equity->user_signed_qty_sum, Int128{7});
  EXPECT_EQ(equity->insurance_signed_qty, Int128{3});
  EXPECT_EQ(equity->delta, Int128{0});
}

TEST(ClearingAuditorTest, DetectsKeyValueSymbolMismatch) {
  {
    // Both futures legs are relabelled as kPerp, so every delta stays zero
    // while both symbols carry a key/value mismatch.
    Scenario s = MakeScenario();
    s.positions.positions_.at(PositionKey{100, kFutures}).symbol_id = kPerp;
    s.positions.positions_.at(PositionKey{101, kFutures}).symbol_id = kPerp;

    const ClearingAuditReport report =
        ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                  s.asset_classes);
    EXPECT_FALSE(report.ok);
    EXPECT_TRUE(report.cash.ok);
    ASSERT_EQ(report.mismatched_symbols.size(), 2u);
    EXPECT_EQ(report.mismatched_symbols[0], kPerp);
    EXPECT_EQ(report.mismatched_symbols[1], kFutures);

    const SymbolPositionAudit* perp = FindAudit(report.positions, kPerp);
    ASSERT_NE(perp, nullptr);
    EXPECT_FALSE(perp->ok);
    EXPECT_EQ(perp->delta, Int128{0});
    const SymbolPositionAudit* futures = FindAudit(report.positions, kFutures);
    ASSERT_NE(futures, nullptr);
    EXPECT_FALSE(futures->ok);
    EXPECT_EQ(futures->delta, Int128{0});
  }
  {
    // A corrupted entry whose key says kPerp but whose value says kEquity
    // also fails the skipped margin-equity symbol instead of passing it.
    Scenario s = MakeScenario();
    margin::Position corrupted;
    corrupted.account_id = 103;
    corrupted.symbol_id = kEquity;
    corrupted.signed_qty = 7;
    s.positions.positions_.emplace(PositionKey{103, kPerp}, corrupted);

    const ClearingAuditReport report =
        ClearingAuditor::AuditAll(s.cash, s.positions, s.insurance,
                                  s.asset_classes);
    EXPECT_FALSE(report.ok);
    EXPECT_TRUE(report.cash.ok);
    ASSERT_EQ(report.mismatched_symbols.size(), 2u);
    EXPECT_EQ(report.mismatched_symbols[0], kPerp);
    EXPECT_EQ(report.mismatched_symbols[1], kEquity);

    const SymbolPositionAudit* equity = FindAudit(report.positions, kEquity);
    ASSERT_NE(equity, nullptr);
    EXPECT_TRUE(equity->skipped);
    EXPECT_FALSE(equity->ok);
    EXPECT_EQ(equity->delta, Int128{0});
  }
}
