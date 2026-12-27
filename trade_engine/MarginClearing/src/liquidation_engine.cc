#include "margin/liquidation_engine.h"

#include <algorithm>
#include <limits>

#include "margin/fixed_math.h"
#include "margin/margin_calculator.h"

namespace margin {
namespace {

constexpr Int128 kInt64Max =
    static_cast<Int128>(std::numeric_limits<Bps>::max());

[[nodiscard]] LiquidationState TargetState(
    Bps worst_risk_ratio_bps, bool is_bankrupt,
    const LiquidationConfig& config) noexcept {
  if (is_bankrupt || worst_risk_ratio_bps >= config.bankruptcy_bps) {
    return LiquidationState::kBankruptcyTakeover;
  }
  if (worst_risk_ratio_bps >= config.partial_deleverage_bps) {
    return LiquidationState::kPartialDeleveraging;
  }
  if (worst_risk_ratio_bps >= config.liquidation_bps) {
    return LiquidationState::kCancellingOrders;
  }
  if (worst_risk_ratio_bps >= config.warning_bps) {
    return LiquidationState::kWarning;
  }
  return LiquidationState::kHealthy;
}

[[nodiscard]] LiquidationState NextState(
    LiquidationState previous, LiquidationState target) noexcept {
  switch (previous) {
    case LiquidationState::kHealthy:
    case LiquidationState::kWarning:
    case LiquidationState::kCancellingOrders:
      return target;
    case LiquidationState::kPartialDeleveraging:
      if (target == LiquidationState::kCancellingOrders) {
        return LiquidationState::kPartialDeleveraging;
      }
      return target;
    case LiquidationState::kBankruptcyTakeover:
      return LiquidationState::kBankruptcyTakeover;
  }
  return previous;
}

[[nodiscard]] LiquidationStatus MapCalcStatus(MarginCalcStatus status) noexcept {
  switch (status) {
    case MarginCalcStatus::kOk:
      return LiquidationStatus::kOk;
    case MarginCalcStatus::kInvalidPrice:
    case MarginCalcStatus::kInvalidMultiplier:
    case MarginCalcStatus::kEmptyRiskTable:
      return LiquidationStatus::kMissingMarketData;
    case MarginCalcStatus::kInvalidPosition:
    case MarginCalcStatus::kInvalidLeverage:
    case MarginCalcStatus::kInvalidTier:
    case MarginCalcStatus::kOverflow:
      return LiquidationStatus::kCalculationError;
  }
  return LiquidationStatus::kCalculationError;
}

[[nodiscard]] bool IsLiquidationState(LiquidationState state) noexcept {
  return state == LiquidationState::kCancellingOrders ||
         state == LiquidationState::kPartialDeleveraging ||
         state == LiquidationState::kBankruptcyTakeover;
}

}  // namespace

LiquidationEngine::LiquidationEngine(LiquidationConfig config) noexcept
    : config_(config) {}

LiquidationState LiquidationEngine::GetState(AccountId account_id) const noexcept {
  const auto it = states_.find(account_id);
  return it == states_.end() ? LiquidationState::kHealthy : it->second;
}

bool LiquidationEngine::CanOpenNewOrder(AccountId account_id) const noexcept {
  const LiquidationState state = GetState(account_id);
  return state == LiquidationState::kHealthy ||
         state == LiquidationState::kWarning;
}

AccountRiskSnapshot LiquidationEngine::EvaluateAccount(
    AccountId account_id, Bps worst_risk_ratio_bps, bool is_bankrupt) {
  AccountRiskSnapshot snapshot;
  snapshot.account_id = account_id;
  snapshot.worst_risk_ratio_bps = worst_risk_ratio_bps;
  snapshot.is_bankrupt = is_bankrupt;

  const LiquidationState previous = GetState(account_id);
  snapshot.previous_state = previous;

  if (!config_.IsValid()) {
    snapshot.new_state = previous;
    snapshot.state_changed = false;
    return snapshot;
  }

  const LiquidationState target =
      TargetState(worst_risk_ratio_bps, is_bankrupt, config_);
  const LiquidationState next = NextState(previous, target);

  snapshot.new_state = next;
  snapshot.state_changed = next != previous;
  SetState(account_id, next);
  return snapshot;
}

bool LiquidationEngine::CompleteTakeover(AccountId account_id) noexcept {
  const auto it = states_.find(account_id);
  if (it == states_.end() ||
      it->second != LiquidationState::kBankruptcyTakeover) {
    return false;
  }
  states_.erase(it);
  return true;
}

ScanResult LiquidationEngine::ScanSymbol(
    SymbolId symbol_id, const PositionLedger& positions,
    const AccountCashLedger& cash_ledger,
    const std::unordered_map<SymbolId, Price>& mark_prices,
    const std::unordered_map<SymbolId, Amount>& contract_multipliers,
    const std::unordered_map<SymbolId, RiskTierTable>& tier_tables) {
  ScanResult result;
  if (!config_.IsValid()) {
    result.status = LiquidationStatus::kInvalidConfig;
    return result;
  }

  const auto& affected = positions.AffectedAccounts(symbol_id);
  if (affected.empty()) {
    return result;
  }

  std::vector<AccountId> account_ids(affected.begin(), affected.end());
  std::sort(account_ids.begin(), account_ids.end());

  std::vector<AccountRiskSnapshot> staged;
  staged.reserve(account_ids.size());

  for (const AccountId account_id : account_ids) {
    Bps worst_risk_ratio_bps = 0;
    bool is_bankrupt = false;

    bool has_cross_position = false;
    Int128 cross_upnl_sum = 0;
    Int128 cross_mm_sum = 0;
    Int128 cross_fee_sum = 0;

    for (const SymbolId position_symbol : positions.AccountSymbols(account_id)) {
      const Position* position_ptr =
          positions.FindPosition(account_id, position_symbol);
      if (position_ptr == nullptr) {
        continue;
      }
      const Position& position = *position_ptr;

      const auto mark_it = mark_prices.find(position_symbol);
      if (mark_it == mark_prices.end()) {
        result.status = LiquidationStatus::kMissingMarketData;
        return result;
      }
      const auto mult_it = contract_multipliers.find(position_symbol);
      if (mult_it == contract_multipliers.end()) {
        result.status = LiquidationStatus::kMissingMarketData;
        return result;
      }
      const auto tier_it = tier_tables.find(position_symbol);
      if (tier_it == tier_tables.end()) {
        result.status = LiquidationStatus::kMissingMarketData;
        return result;
      }

      if (position.margin_mode == MarginMode::kIsolated) {
        const MarginMetrics metrics = MarginCalculator::CalculateIsolated(
            position, mark_it->second, mult_it->second, tier_it->second);
        if (metrics.status != MarginCalcStatus::kOk) {
          result.status = MapCalcStatus(metrics.status);
          return result;
        }
        if (metrics.risk_ratio_bps > worst_risk_ratio_bps) {
          worst_risk_ratio_bps = metrics.risk_ratio_bps;
        }
        if (metrics.equity <= metrics.close_fee || metrics.equity <= 0) {
          is_bankrupt = true;
        }
      } else {
        has_cross_position = true;
        const MarginCalculator::PositionValuation valuation =
            MarginCalculator::EvaluatePosition(
                position, mark_it->second, mult_it->second, tier_it->second);
        if (valuation.status != MarginCalcStatus::kOk) {
          result.status = MapCalcStatus(valuation.status);
          return result;
        }
        cross_upnl_sum += static_cast<Int128>(valuation.unrealized_pnl);
        cross_mm_sum += static_cast<Int128>(valuation.maint_margin);
        cross_fee_sum += static_cast<Int128>(valuation.close_fee);
      }
    }

    if (has_cross_position) {
      const Int128 cross_equity =
          static_cast<Int128>(cash_ledger.GetWalletBalance(account_id)) +
          cross_upnl_sum;
      const Int128 cross_required = cross_mm_sum + cross_fee_sum;
      Int128 cross_risk_ratio_bps = 0;
      if (cross_equity < 0) {
        cross_risk_ratio_bps = kInt64Max;
      } else if (cross_equity == 0) {
        cross_risk_ratio_bps = cross_required > 0 ? kInt64Max : 0;
      } else {
        Int128 product = 0;
        if (!CheckedMul128(cross_required,
                           static_cast<Int128>(kBpsScale), product)) {
          result.status = LiquidationStatus::kCalculationError;
          return result;
        }
        const Int128 ratio = DivRoundUp(product, cross_equity);
        cross_risk_ratio_bps = ratio >= kInt64Max ? kInt64Max : ratio;
      }
      if (cross_risk_ratio_bps > worst_risk_ratio_bps) {
        worst_risk_ratio_bps = static_cast<Bps>(cross_risk_ratio_bps);
      }
      if (cross_equity <= cross_fee_sum || cross_equity <= 0) {
        is_bankrupt = true;
      }
    }

    const LiquidationState previous = GetState(account_id);
    const LiquidationState target =
        TargetState(worst_risk_ratio_bps, is_bankrupt, config_);
    const LiquidationState next = NextState(previous, target);

    AccountRiskSnapshot snapshot;
    snapshot.account_id = account_id;
    snapshot.worst_risk_ratio_bps = worst_risk_ratio_bps;
    snapshot.is_bankrupt = is_bankrupt;
    snapshot.previous_state = previous;
    snapshot.new_state = next;
    snapshot.state_changed = next != previous;
    staged.push_back(snapshot);
  }

  result.warning_accounts.reserve(staged.size());
  result.liquidation_accounts.reserve(staged.size());
  states_.reserve(states_.size() + staged.size());
  result.accounts_evaluated = staged.size();
  for (const AccountRiskSnapshot& snapshot : staged) {
    SetState(snapshot.account_id, snapshot.new_state);
    if (snapshot.new_state == LiquidationState::kWarning) {
      result.warning_accounts.push_back(snapshot);
    } else if (IsLiquidationState(snapshot.new_state)) {
      result.liquidation_accounts.push_back(snapshot);
    }
  }
  return result;
}

void LiquidationEngine::SetState(AccountId account_id,
                                 LiquidationState state) {
  if (state == LiquidationState::kHealthy) {
    states_.erase(account_id);
  } else {
    states_[account_id] = state;
  }
}

void LiquidationEngine::Reset() noexcept { states_.clear(); }

}  // namespace margin
