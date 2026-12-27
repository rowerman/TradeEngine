#pragma once

#include <cstddef>
#include <cstdint>

#include "margin/cash_ledger.h"
#include "margin/position_ledger.h"
#include "margin/types.h"

namespace margin {

enum class [[nodiscard]] FundingStatus : std::uint8_t {
  kOk = 0,
  kInvalidPrice,
  kInvalidMultiplier,
  kInvalidRate,
  kZeroSumViolation,
  kInsufficientBalance,
  kAccountNotFound,
  kOverflow,
  kInvalidAmount,
};

struct FundingSettlementResult {
  FundingStatus status{FundingStatus::kOk};
  std::size_t accounts_settled{0};
  // Sum of signed cash deltas applied to users (negative = paid, positive =
  // received).
  Int128 total_user_delta{0};
  // Exact residual added to dust_pool so total_user_delta + dust_delta == 0.
  Amount dust_delta{0};
  Int128 total_paid{0};      // sum of amounts paid by payers (>= 0)
  Int128 total_received{0};  // sum of amounts received by receivers (>= 0)
};

struct InterestSettlementResult {
  FundingStatus status{FundingStatus::kOk};
  Amount interest_charged{0};
};

// Settles periodic funding and margin interest using pure Int128 fixed-point
// arithmetic on the frozen kClearingScale.
//
// Funding deltas are floored toward negative infinity for every user, which
// is the conservative §1.1 direction for both sides: payers pay at least the
// exact amount and receivers receive at most it. Because positions are
// zero-sum, sum(user_deltas) <= 0 and the residual (-sum(user_deltas)) is
// credited to dust_pool, keeping total_user_delta + dust_delta == 0 exactly.
class FundingAndInterestSettler {
 public:
  // funding_rate_1e8 is a signed rate scaled by kClearingScale and must
  // satisfy |funding_rate_1e8| < kClearingScale. A positive rate makes longs
  // (signed_qty > 0) pay shorts; a negative rate makes shorts pay longs.
  // Settlement is atomic: on any failure the ledger is left untouched.
  [[nodiscard]] static FundingSettlementResult SettleFunding(
      SymbolId symbol_id, Price mark_price, Amount contract_multiplier,
      std::int64_t funding_rate_1e8, const PositionLedger& positions,
      AccountCashLedger& cash_ledger);

  // Charges rounded-up margin interest into interest_pool. borrowed_principal
  // must be >= 0 and interest_rate_1e8 must be in [0, kClearingScale).
  [[nodiscard]] static InterestSettlementResult SettleMarginInterest(
      AccountId account_id, Int128 borrowed_principal_1e8,
      std::int64_t interest_rate_1e8, AccountCashLedger& cash_ledger);
};

}  // namespace margin
