#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "margin/insurance_adl.h"
#include "margin/position_ledger.h"
#include "margin/types.h"

namespace {

using margin::AccountId;
using margin::AdlCandidateInput;
using margin::AdlMatch;
using margin::AdlPlan;
using margin::AdlSelector;
using margin::AdlStatus;
using margin::Amount;
using margin::FillResult;
using margin::InsuranceFund;
using margin::Int128;
using margin::kClearingScale;
using margin::MarginMode;
using margin::PositionLedger;
using margin::PositionStatus;
using margin::Price;
using margin::Qty;
using margin::SymbolId;

constexpr Amount S = kClearingScale;
constexpr Price kEntry = 1'000 * S;
constexpr Price kMark = 800 * S;
constexpr Price kBankruptcy = 700 * S;
constexpr Amount kMult = S;

void Open(PositionLedger& ledger, AccountId account, SymbolId symbol, Qty qty,
          Price entry, MarginMode mode = MarginMode::kCross) {
  const FillResult result =
      ledger.ApplyFill(account, symbol, qty, entry, kMult, mode);
  EXPECT_EQ(result.status, PositionStatus::kOk);
}

AdlCandidateInput Candidate(AccountId account, Qty qty, Amount pnl,
                            Amount equity, SymbolId symbol = 1) {
  AdlCandidateInput input;
  input.account_id = account;
  input.symbol_id = symbol;
  input.signed_qty = qty;
  input.unrealized_pnl = pnl;
  input.equity = equity;
  return input;
}

}  // namespace

static_assert(std::is_empty_v<AdlSelector>);

TEST(InsuranceFundTest, InjectAndAbsorbSurplus) {
  InsuranceFund fund;
  EXPECT_EQ(fund.wallet_balance(), 0);
  EXPECT_TRUE(fund.is_depleted());
  EXPECT_EQ(fund.total_injected(), Int128{0});
  EXPECT_EQ(fund.total_payout(), Int128{0});

  EXPECT_FALSE(fund.Inject(0));
  EXPECT_FALSE(fund.Inject(-1));
  EXPECT_TRUE(fund.Inject(100 * S));
  EXPECT_EQ(fund.wallet_balance(), 100 * S);
  EXPECT_EQ(fund.total_injected(), static_cast<Int128>(100 * S));
  EXPECT_FALSE(fund.is_depleted());

  EXPECT_FALSE(fund.AbsorbSurplus(0));
  EXPECT_FALSE(fund.AbsorbSurplus(-5 * S));
  EXPECT_TRUE(fund.AbsorbSurplus(50 * S));
  EXPECT_EQ(fund.wallet_balance(), 150 * S);
  EXPECT_EQ(fund.total_injected(), static_cast<Int128>(150 * S));
  EXPECT_EQ(fund.total_payout(), Int128{0});

  InsuranceFund max_fund;
  const Amount max_amount = std::numeric_limits<Amount>::max();
  EXPECT_TRUE(max_fund.Inject(max_amount));
  EXPECT_EQ(max_fund.wallet_balance(), max_amount);
  EXPECT_FALSE(max_fund.Inject(1));
  EXPECT_FALSE(max_fund.AbsorbSurplus(1));
  EXPECT_EQ(max_fund.wallet_balance(), max_amount);
  EXPECT_EQ(max_fund.total_injected(), static_cast<Int128>(max_amount));
}

TEST(InsuranceFundTest, CoverDeficitFullPartialAndZero) {
  InsuranceFund fund;

  // Zero deficit is trivially covered and resets outputs.
  Amount covered = 77;
  Amount uncovered = 88;
  EXPECT_TRUE(fund.CoverDeficit(0, covered, uncovered));
  EXPECT_EQ(covered, 0);
  EXPECT_EQ(uncovered, 0);

  // Negative deficit rejected with outputs untouched.
  covered = 77;
  uncovered = 88;
  EXPECT_FALSE(fund.CoverDeficit(-1, covered, uncovered));
  EXPECT_EQ(covered, 77);
  EXPECT_EQ(uncovered, 88);
  EXPECT_EQ(fund.wallet_balance(), 0);

  ASSERT_TRUE(fund.Inject(100 * S));

  // Full cover leaves remainder in wallet.
  EXPECT_TRUE(fund.CoverDeficit(30 * S, covered, uncovered));
  EXPECT_EQ(covered, 30 * S);
  EXPECT_EQ(uncovered, 0);
  EXPECT_EQ(fund.wallet_balance(), 70 * S);
  EXPECT_EQ(fund.total_payout(), static_cast<Int128>(30 * S));
  EXPECT_FALSE(fund.is_depleted());

  // Partial cover drains the wallet to exactly zero.
  EXPECT_TRUE(fund.CoverDeficit(100 * S, covered, uncovered));
  EXPECT_EQ(covered, 70 * S);
  EXPECT_EQ(uncovered, 30 * S);
  EXPECT_EQ(fund.wallet_balance(), 0);
  EXPECT_EQ(fund.total_payout(), static_cast<Int128>(100 * S));
  EXPECT_EQ(fund.total_injected(), static_cast<Int128>(100 * S));
  EXPECT_TRUE(fund.is_depleted());

  // Depleted fund covers nothing and reports the full deficit uncovered.
  EXPECT_TRUE(fund.CoverDeficit(5 * S, covered, uncovered));
  EXPECT_EQ(covered, 0);
  EXPECT_EQ(uncovered, 5 * S);
  EXPECT_EQ(fund.wallet_balance(), 0);
  EXPECT_EQ(fund.total_payout(), static_cast<Int128>(100 * S));
}

TEST(InsuranceFundTest, ApplyPositionDeltaTracksAndErasesBuckets) {
  InsuranceFund fund;
  EXPECT_EQ(fund.GetPositionQty(1), 0);
  EXPECT_TRUE(fund.positions().empty());

  // Zero delta on a missing symbol does not create an empty bucket.
  EXPECT_TRUE(fund.ApplyPositionDelta(1, 0));
  EXPECT_TRUE(fund.positions().empty());

  EXPECT_TRUE(fund.ApplyPositionDelta(1, 5));
  EXPECT_EQ(fund.GetPositionQty(1), 5);
  EXPECT_EQ(fund.positions().size(), 1u);
  EXPECT_TRUE(fund.ApplyPositionDelta(1, -2));
  EXPECT_EQ(fund.GetPositionQty(1), 3);
  EXPECT_TRUE(fund.ApplyPositionDelta(2, -7));
  EXPECT_EQ(fund.GetPositionQty(2), -7);
  EXPECT_EQ(fund.positions().size(), 2u);

  // Returning to zero erases the bucket.
  EXPECT_TRUE(fund.ApplyPositionDelta(1, -3));
  EXPECT_EQ(fund.GetPositionQty(1), 0);
  EXPECT_EQ(fund.positions().count(1), 0u);
  EXPECT_EQ(fund.positions().size(), 1u);

  // Positive overflow is rejected and leaves state untouched.
  const Qty max_qty = std::numeric_limits<Qty>::max();
  const Qty min_qty = std::numeric_limits<Qty>::min();
  EXPECT_TRUE(fund.ApplyPositionDelta(1, max_qty));
  EXPECT_FALSE(fund.ApplyPositionDelta(1, 1));
  EXPECT_EQ(fund.GetPositionQty(1), max_qty);

  // Negative overflow is rejected and leaves state untouched.
  EXPECT_TRUE(fund.ApplyPositionDelta(2, min_qty - (-7)));
  EXPECT_EQ(fund.GetPositionQty(2), min_qty);
  EXPECT_FALSE(fund.ApplyPositionDelta(2, -1));
  EXPECT_EQ(fund.GetPositionQty(2), min_qty);
}

TEST(AdlSelectorTest, RankingUsesExactRatioAndAccountIdTieBreak) {
  // Bankrupt long; candidates must be short with positive uPnL and equity.
  const std::vector<AdlCandidateInput> candidates{
      Candidate(4, -5, 50, 100),    // 0.5
      Candidate(2, -5, 200, 1000),  // 0.2, tie with account 3
      Candidate(3, -5, 100, 500),   // 0.2
      Candidate(1, -5, 100, 1000),  // 0.1
      Candidate(11, -6, 400, 1000), // 0.4
      Candidate(5, -5, 500, 0),     // zero equity: skipped
      Candidate(6, -5, 500, -100),  // negative equity: skipped
      Candidate(7, -5, 0, 1000),    // zero uPnL: skipped
      Candidate(8, -5, -50, 100),   // losing: skipped
      Candidate(9, -5, 500, 100, 2),  // other symbol: skipped
      Candidate(10, 5, 500, 100),   // same sign as bankrupt: skipped
      Candidate(12, 0, 500, 100),   // zero qty: skipped
  };

  const AdlPlan plan =
      AdlSelector::BuildPlan(1, 26, kBankruptcy, candidates);
  ASSERT_EQ(plan.status, AdlStatus::kOk);
  EXPECT_EQ(plan.settlement_price, kBankruptcy);
  EXPECT_EQ(plan.total_matched_abs_qty, 26);
  EXPECT_EQ(plan.remaining_abs_qty, 0);
  ASSERT_EQ(plan.matches.size(), 5u);

  const std::vector<AccountId> expected_ids{4, 11, 2, 3, 1};
  const std::vector<Qty> expected_abs{5, 6, 5, 5, 5};
  for (std::size_t i = 0; i < plan.matches.size(); ++i) {
    const AdlMatch& match = plan.matches[i];
    EXPECT_EQ(match.account_id, expected_ids[i]);
    EXPECT_EQ(match.symbol_id, 1u);
    EXPECT_EQ(match.close_abs_qty, expected_abs[i]);
    // Bankrupt is long, so counterparties receive positive (buy) closes.
    EXPECT_EQ(match.close_qty, expected_abs[i]);
  }
  EXPECT_EQ(plan.matches[0].score_pnl, 50);
  EXPECT_EQ(plan.matches[0].score_equity, 100);
  EXPECT_EQ(plan.matches[1].score_pnl, 400);
  EXPECT_EQ(plan.matches[1].score_equity, 1000);

  // Mirror case: bankrupt short delegates to long counterparties.
  const std::vector<AdlCandidateInput> longs{
      Candidate(20, 3, 90, 100),
      Candidate(21, 4, 10, 100),
  };
  const AdlPlan short_plan =
      AdlSelector::BuildPlan(1, -5, kBankruptcy, longs);
  ASSERT_EQ(short_plan.status, AdlStatus::kOk);
  ASSERT_EQ(short_plan.matches.size(), 2u);
  EXPECT_EQ(short_plan.matches[0].account_id, 20u);
  EXPECT_EQ(short_plan.matches[0].close_qty, -3);
  EXPECT_EQ(short_plan.matches[0].close_abs_qty, 3);
  EXPECT_EQ(short_plan.matches[1].account_id, 21u);
  EXPECT_EQ(short_plan.matches[1].close_qty, -2);
  EXPECT_EQ(short_plan.matches[1].close_abs_qty, 2);
  EXPECT_EQ(short_plan.total_matched_abs_qty, 5);
  EXPECT_EQ(short_plan.remaining_abs_qty, 0);
}

TEST(AdlSelectorTest, Int128CrossMultiplicationIsExact) {
  const Qty i64_max = std::numeric_limits<Qty>::max();
  // Both products fit in Int128 yet are indistinguishable in double.
  const std::vector<AdlCandidateInput> candidates{
      Candidate(20, -1, i64_max, i64_max),          // ratio == 1
      Candidate(21, -1, i64_max, i64_max - 1),      // ratio slightly > 1
  };
  const AdlPlan plan =
      AdlSelector::BuildPlan(1, 2, kBankruptcy, candidates);
  ASSERT_EQ(plan.status, AdlStatus::kOk);
  ASSERT_EQ(plan.matches.size(), 2u);
  EXPECT_EQ(plan.matches[0].account_id, 21u);
  EXPECT_EQ(plan.matches[1].account_id, 20u);
}

TEST(AdlSelectorTest, InsufficientCounterpartiesReturnsPartialPlan) {
  const std::vector<AdlCandidateInput> candidates{
      Candidate(2, -6, 100, 100),
      Candidate(3, -4, 0, 100),  // ineligible
  };
  const AdlPlan plan =
      AdlSelector::BuildPlan(1, 10, kBankruptcy, candidates);
  EXPECT_EQ(plan.status, AdlStatus::kInsufficientCounterparties);
  EXPECT_EQ(plan.settlement_price, kBankruptcy);
  ASSERT_EQ(plan.matches.size(), 1u);
  EXPECT_EQ(plan.matches[0].account_id, 2u);
  EXPECT_EQ(plan.matches[0].close_abs_qty, 6);
  EXPECT_EQ(plan.total_matched_abs_qty, 6);
  EXPECT_EQ(plan.remaining_abs_qty, 4);

  const AdlPlan empty_plan = AdlSelector::BuildPlan(1, 10, kBankruptcy, {});
  EXPECT_EQ(empty_plan.status, AdlStatus::kInsufficientCounterparties);
  EXPECT_TRUE(empty_plan.matches.empty());
  EXPECT_EQ(empty_plan.total_matched_abs_qty, 0);
  EXPECT_EQ(empty_plan.remaining_abs_qty, 10);
  EXPECT_EQ(empty_plan.settlement_price, kBankruptcy);
}

TEST(AdlSelectorTest, InvalidInputsAndInt64MinSafety) {
  const std::vector<AdlCandidateInput> valid_candidate{
      Candidate(2, -1, 100, 100)};

  EXPECT_EQ(AdlSelector::BuildPlan(1, 0, kBankruptcy, valid_candidate).status,
            AdlStatus::kInvalidInput);
  EXPECT_EQ(
      AdlSelector::BuildPlan(1, 5, 0, valid_candidate).status,
      AdlStatus::kInvalidInput);
  EXPECT_EQ(
      AdlSelector::BuildPlan(1, 5, -1, valid_candidate).status,
      AdlStatus::kInvalidInput);

  const Qty i64_max = std::numeric_limits<Qty>::max();
  const Qty i64_min = std::numeric_limits<Qty>::min();

  // Bankrupt INT64_MIN short against an INT64_MAX long: magnitude arithmetic
  // must not negate INT64_MIN in 64-bit.
  {
    const std::vector<AdlCandidateInput> candidates{
        Candidate(2, i64_max, 100, 100)};
    const AdlPlan plan =
        AdlSelector::BuildPlan(1, i64_min, kBankruptcy, candidates);
    ASSERT_EQ(plan.status, AdlStatus::kInsufficientCounterparties);
    EXPECT_EQ(plan.settlement_price, kBankruptcy);
    ASSERT_EQ(plan.matches.size(), 1u);
    EXPECT_EQ(plan.matches[0].close_qty, -i64_max);
    EXPECT_EQ(plan.matches[0].close_abs_qty, i64_max);
    EXPECT_EQ(plan.total_matched_abs_qty, i64_max);
    EXPECT_EQ(plan.remaining_abs_qty, 1);
  }

  // Counterparty INT64_MIN short is safe too; only 5 units are needed.
  {
    const std::vector<AdlCandidateInput> candidates{
        Candidate(2, i64_min, 100, 100)};
    const AdlPlan plan =
        AdlSelector::BuildPlan(1, 5, kBankruptcy, candidates);
    ASSERT_EQ(plan.status, AdlStatus::kOk);
    ASSERT_EQ(plan.matches.size(), 1u);
    EXPECT_EQ(plan.matches[0].close_qty, 5);
    EXPECT_EQ(plan.matches[0].close_abs_qty, 5);
    EXPECT_EQ(plan.remaining_abs_qty, 0);
  }

  // Full |INT64_MIN| residual cannot fit in Qty: reported as overflow.
  {
    const AdlPlan plan = AdlSelector::BuildPlan(1, i64_min, kBankruptcy, {});
    EXPECT_EQ(plan.status, AdlStatus::kOverflow);
    EXPECT_TRUE(plan.matches.empty());
    EXPECT_EQ(plan.settlement_price, kBankruptcy);
  }
}

TEST(AdlSelectorTest, LedgerPlanSettlesStrictlyAtBankruptcyPrice) {
  PositionLedger ledger;
  Open(ledger, 1, 1, 10, kEntry);   // bankrupt long
  Open(ledger, 2, 1, -4, kEntry);   // profitable short peer
  Open(ledger, 3, 1, -6, kEntry);   // profitable short peer

  const std::unordered_map<AccountId, Amount> equities{
      {1, 1 * S}, {2, 500 * S}, {3, 500 * S}};
  const AdlPlan plan = AdlSelector::BuildPlanFromLedger(
      1, 1, 10, kBankruptcy, kMark, kMult, ledger, equities);

  ASSERT_EQ(plan.status, AdlStatus::kOk);
  EXPECT_EQ(plan.settlement_price, kBankruptcy);
  EXPECT_NE(plan.settlement_price, kMark);
  EXPECT_EQ(plan.total_matched_abs_qty, 10);
  EXPECT_EQ(plan.remaining_abs_qty, 0);
  ASSERT_EQ(plan.matches.size(), 2u);

  // uPnL at mark=800S: short 4 -> 800S, short 6 -> 1200S; equal equity so
  // account 3 ranks first. Bankrupt account 1 is never a candidate.
  std::vector<AccountId> ids;
  for (const AdlMatch& match : plan.matches) {
    ids.push_back(match.account_id);
    // Iron law: every match settles strictly at bankruptcy_price.
    EXPECT_EQ(match.settlement_price, kBankruptcy);
    EXPECT_NE(match.settlement_price, kMark);
    EXPECT_GT(match.score_pnl, 0);
    EXPECT_GT(match.score_equity, 0);
  }
  EXPECT_EQ(ids, (std::vector<AccountId>{3, 2}));
  EXPECT_EQ(plan.matches[0].score_pnl, 1'200 * S);
  EXPECT_EQ(plan.matches[0].close_qty, 6);
  EXPECT_EQ(plan.matches[1].score_pnl, 800 * S);
  EXPECT_EQ(plan.matches[1].close_qty, 4);
}

TEST(AdlSelectorTest, EndToEndFlattingConservesCashAndPositions) {
  PositionLedger ledger;
  Open(ledger, 1, 1, 10, kEntry);   // bankrupt long
  Open(ledger, 2, 1, -4, kEntry);   // short peer
  Open(ledger, 3, 1, -6, kEntry);   // short peer

  // Insurance fund is drained by a larger deficit, triggering ADL.
  InsuranceFund fund;
  ASSERT_TRUE(fund.Inject(500 * S));
  Amount covered = 0;
  Amount uncovered = 0;
  ASSERT_TRUE(fund.CoverDeficit(3'000 * S, covered, uncovered));
  EXPECT_EQ(covered, 500 * S);
  EXPECT_EQ(uncovered, 2'500 * S);
  EXPECT_EQ(fund.wallet_balance(), 0);
  EXPECT_TRUE(fund.is_depleted());

  const std::unordered_map<AccountId, Amount> equities{
      {2, 1'000 * S}, {3, 200 * S}};
  const AdlPlan plan = AdlSelector::BuildPlanFromLedger(
      1, 1, 10, kBankruptcy, kMark, kMult, ledger, equities);
  ASSERT_EQ(plan.status, AdlStatus::kOk);
  EXPECT_EQ(plan.settlement_price, kBankruptcy);
  ASSERT_EQ(plan.matches.size(), 2u);

  // Close the bankrupt position at bankruptcy_price.
  const FillResult bankrupt_fill = ledger.ApplyFill(
      1, 1, -10, plan.settlement_price, kMult);
  ASSERT_EQ(bankrupt_fill.status, PositionStatus::kOk);
  EXPECT_TRUE(bankrupt_fill.position_closed);
  EXPECT_EQ(bankrupt_fill.realized_pnl, -3'000 * S);

  // Apply counterparty legs at each match's settlement_price.
  Int128 total_realized_pnl = static_cast<Int128>(bankrupt_fill.realized_pnl);
  for (const AdlMatch& match : plan.matches) {
    EXPECT_EQ(match.settlement_price, kBankruptcy);
    EXPECT_NE(match.settlement_price, kMark);
    const FillResult peer_fill = ledger.ApplyFill(
        match.account_id, match.symbol_id, match.close_qty,
        match.settlement_price, kMult);
    ASSERT_EQ(peer_fill.status, PositionStatus::kOk);
    EXPECT_TRUE(peer_fill.position_closed);
    total_realized_pnl += static_cast<Int128>(peer_fill.realized_pnl);
  }

  // Exact cash/PnL conservation: sum of realized PnL across all closed legs
  // is strictly zero, and the symbol nets to exact zero open quantity.
  EXPECT_EQ(total_realized_pnl, Int128{0});
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{0});
  EXPECT_EQ(ledger.position_count(), 0u);
  EXPECT_TRUE(ledger.AffectedAccounts(1).empty());
  EXPECT_EQ(ledger.FindPosition(1, 1), nullptr);
  EXPECT_EQ(ledger.FindPosition(2, 1), nullptr);
  EXPECT_EQ(ledger.FindPosition(3, 1), nullptr);
}

TEST(AdlSelectorTest, LedgerPlanSkipsBankruptAndGuardsEquity) {
  PositionLedger ledger;
  Open(ledger, 1, 1, 10, kEntry);  // bankrupt long
  Open(ledger, 2, 1, -4, kEntry);  // short with zero equity: skipped
  Open(ledger, 3, 1, -4, kEntry);  // short with no equity entry: skipped
  Open(ledger, 4, 1, 4, kEntry);   // long: same sign, losing at crash: skipped
  Open(ledger, 5, 1, -4, kEntry);  // short with negative equity: skipped

  const std::unordered_map<AccountId, Amount> equities{
      {2, 0}, {4, 100 * S}, {5, -100 * S}, {1, 100 * S}};
  const AdlPlan plan = AdlSelector::BuildPlanFromLedger(
      1, 1, 10, kBankruptcy, kMark, kMult, ledger, equities);
  EXPECT_EQ(plan.status, AdlStatus::kInsufficientCounterparties);
  EXPECT_TRUE(plan.matches.empty());
  EXPECT_EQ(plan.remaining_abs_qty, 10);
  EXPECT_EQ(plan.settlement_price, kBankruptcy);

  // Invalid market data / inputs are rejected.
  EXPECT_EQ(AdlSelector::BuildPlanFromLedger(1, 1, 0, kBankruptcy, kMark,
                                             kMult, ledger, equities)
                .status,
            AdlStatus::kInvalidInput);
  EXPECT_EQ(AdlSelector::BuildPlanFromLedger(1, 1, 10, 0, kMark, kMult,
                                             ledger, equities)
                .status,
            AdlStatus::kInvalidInput);
  EXPECT_EQ(AdlSelector::BuildPlanFromLedger(1, 1, 10, kBankruptcy, 0, kMult,
                                             ledger, equities)
                .status,
            AdlStatus::kInvalidInput);
  EXPECT_EQ(AdlSelector::BuildPlanFromLedger(1, 1, 10, kBankruptcy, kMark, 0,
                                             ledger, equities)
                .status,
            AdlStatus::kInvalidInput);
}

TEST(AdlSelectorTest, LedgerPlanOverflowIsReported) {
  PositionLedger ledger;
  const Price tiny = 1;
  Open(ledger, 2, 1, 10, tiny);
  const std::unordered_map<AccountId, Amount> equities{{2, 100 * S}};
  const Price max_price = std::numeric_limits<Price>::max();
  const Amount max_mult = std::numeric_limits<Amount>::max();

  const AdlPlan plan = AdlSelector::BuildPlanFromLedger(
      1, 1, -10, kBankruptcy, max_price, max_mult, ledger, equities);
  EXPECT_EQ(plan.status, AdlStatus::kOverflow);
  EXPECT_TRUE(plan.matches.empty());
  EXPECT_EQ(plan.settlement_price, kBankruptcy);
}

TEST(AdlSelectorTest, IneligiblePositionsDoNotTriggerOverflow) {
  PositionLedger ledger;
  const Price tiny = 1;
  const Price mark = S;
  const Amount max_mult = std::numeric_limits<Amount>::max();
  // Same-side (long) and zero-equity short positions would overflow their
  // uPnL with these inputs, but must be filtered before uPnL math.
  Open(ledger, 1, 1, 1, kEntry);    // bankrupt long
  Open(ledger, 2, 1, 10, tiny);     // same side as bankrupt long
  Open(ledger, 3, 1, -10, tiny);    // opposite side, zero equity
  Open(ledger, 4, 1, -1, 2 * S);    // valid eligible counterparty

  const std::unordered_map<AccountId, Amount> equities{
      {2, 100 * S}, {3, 0}, {4, 500 * S}};

  const AdlPlan plan = AdlSelector::BuildPlanFromLedger(
      1, 1, 1, kBankruptcy, mark, max_mult, ledger, equities);
  ASSERT_EQ(plan.status, AdlStatus::kOk);
  ASSERT_EQ(plan.matches.size(), 1u);
  EXPECT_EQ(plan.matches[0].account_id, 4u);
  EXPECT_EQ(plan.matches[0].close_abs_qty, 1);
  EXPECT_EQ(plan.total_matched_abs_qty, 1);
  EXPECT_EQ(plan.remaining_abs_qty, 0);
}
