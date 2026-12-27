#include "margin/funding_settler.h"

#include <utility>
#include <vector>

#include "margin/fixed_math.h"

namespace margin {
namespace {

constexpr Int128 kFundingDenominator =
    static_cast<Int128>(kClearingScale) * static_cast<Int128>(kClearingScale);

[[nodiscard]] FundingStatus MapLedgerStatus(LedgerStatus status) noexcept {
  switch (status) {
    case LedgerStatus::kOk:
      return FundingStatus::kOk;
    case LedgerStatus::kInvalidAmount:
      return FundingStatus::kInvalidAmount;
    case LedgerStatus::kAccountNotFound:
      return FundingStatus::kAccountNotFound;
    case LedgerStatus::kInsufficientBalance:
      return FundingStatus::kInsufficientBalance;
    case LedgerStatus::kOverflow:
      return FundingStatus::kOverflow;
    case LedgerStatus::kInvalidFeeRate:
      return FundingStatus::kInvalidRate;
    case LedgerStatus::kDuplicateId:
      return FundingStatus::kOverflow;
  }
  return FundingStatus::kOverflow;
}

}  // namespace

FundingSettlementResult FundingAndInterestSettler::SettleFunding(
    SymbolId symbol_id, Price mark_price, Amount contract_multiplier,
    std::int64_t funding_rate_1e8, const PositionLedger& positions,
    AccountCashLedger& cash_ledger) {
  if (mark_price <= 0) {
    return {FundingStatus::kInvalidPrice};
  }
  if (contract_multiplier <= 0) {
    return {FundingStatus::kInvalidMultiplier};
  }
  if (funding_rate_1e8 <= -kClearingScale ||
      funding_rate_1e8 >= kClearingScale) {
    return {FundingStatus::kInvalidRate};
  }
  if (positions.SumSignedQty(symbol_id) != 0) {
    return {FundingStatus::kZeroSumViolation};
  }
  if (funding_rate_1e8 == 0) {
    return {};
  }

  const auto& affected = positions.AffectedAccounts(symbol_id);
  if (affected.empty()) {
    return {};
  }

  std::vector<std::pair<AccountId, Amount>> deltas;
  deltas.reserve(affected.size());
  Int128 total_user_delta = 0;
  Int128 total_paid = 0;
  Int128 total_received = 0;

  for (const AccountId account_id : affected) {
    const Position* position = positions.FindPosition(account_id, symbol_id);
    if (position == nullptr) {
      continue;
    }

    Int128 product = 0;
    if (!CheckedMul128(-static_cast<Int128>(position->signed_qty),
                       static_cast<Int128>(contract_multiplier), product) ||
        !CheckedMul128(product, static_cast<Int128>(mark_price), product) ||
        !CheckedMul128(product, static_cast<Int128>(funding_rate_1e8),
                       product)) {
      return {FundingStatus::kOverflow};
    }
    const Int128 delta_128 = DivRoundDown(product, kFundingDenominator);
    Amount delta = 0;
    if (!CheckedNarrowToInt64(delta_128, delta)) {
      return {FundingStatus::kOverflow};
    }

    total_user_delta += static_cast<Int128>(delta);
    if (delta < 0) {
      total_paid += -static_cast<Int128>(delta);
    } else if (delta > 0) {
      total_received += static_cast<Int128>(delta);
    }
    deltas.emplace_back(account_id, delta);
  }

  const Int128 dust_128 = -total_user_delta;
  Amount dust_delta = 0;
  if (!CheckedNarrowToInt64(dust_128, dust_delta)) {
    return {FundingStatus::kOverflow};
  }

  const LedgerStatus ledger_status =
      cash_ledger.ApplyFundingBatch(deltas, dust_delta);
  if (ledger_status != LedgerStatus::kOk) {
    return {MapLedgerStatus(ledger_status)};
  }

  FundingSettlementResult result;
  result.accounts_settled = deltas.size();
  result.total_user_delta = total_user_delta;
  result.dust_delta = dust_delta;
  result.total_paid = total_paid;
  result.total_received = total_received;
  return result;
}

InterestSettlementResult FundingAndInterestSettler::SettleMarginInterest(
    AccountId account_id, Int128 borrowed_principal_1e8,
    std::int64_t interest_rate_1e8, AccountCashLedger& cash_ledger) {
  if (borrowed_principal_1e8 < 0) {
    return {FundingStatus::kInvalidAmount};
  }
  if (interest_rate_1e8 < 0 || interest_rate_1e8 >= kClearingScale) {
    return {FundingStatus::kInvalidRate};
  }

  Int128 product = 0;
  if (!CheckedMul128(borrowed_principal_1e8,
                     static_cast<Int128>(interest_rate_1e8), product)) {
    return {FundingStatus::kOverflow};
  }
  const Int128 interest_128 =
      DivRoundUp(product, static_cast<Int128>(kClearingScale));
  Amount interest = 0;
  if (!CheckedNarrowToInt64(interest_128, interest)) {
    return {FundingStatus::kOverflow};
  }

  const LedgerStatus ledger_status =
      cash_ledger.CollectInterest(account_id, interest);
  if (ledger_status != LedgerStatus::kOk) {
    return {MapLedgerStatus(ledger_status)};
  }

  InterestSettlementResult result;
  result.interest_charged = interest;
  return result;
}

}  // namespace margin
