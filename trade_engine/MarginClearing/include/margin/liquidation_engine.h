#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "margin/cash_ledger.h"
#include "margin/position_ledger.h"
#include "margin/risk_tier.h"
#include "margin/types.h"

namespace margin {

enum class [[nodiscard]] LiquidationState : std::uint8_t {
  kHealthy = 0,
  kWarning,
  kCancellingOrders,
  kPartialDeleveraging,
  kBankruptcyTakeover,
};

struct LiquidationConfig {
  Bps warning_bps{8000};
  Bps liquidation_bps{10000};
  Bps partial_deleverage_bps{11000};
  Bps bankruptcy_bps{12500};

  [[nodiscard]] constexpr bool IsValid() const noexcept {
    return warning_bps > 0 && warning_bps < liquidation_bps &&
           liquidation_bps <= partial_deleverage_bps &&
           partial_deleverage_bps <= bankruptcy_bps;
  }
};

enum class [[nodiscard]] LiquidationStatus : std::uint8_t {
  kOk = 0,
  kInvalidConfig,
  kMissingMarketData,
  kCalculationError,
  kInvalidTransition,
};

struct AccountRiskSnapshot {
  AccountId account_id{0};
  Bps worst_risk_ratio_bps{0};
  bool is_bankrupt{false};
  LiquidationState previous_state{LiquidationState::kHealthy};
  LiquidationState new_state{LiquidationState::kHealthy};
  bool state_changed{false};
};

struct ScanResult {
  LiquidationStatus status{LiquidationStatus::kOk};
  std::size_t accounts_evaluated{0};
  std::vector<AccountRiskSnapshot> warning_accounts;
  // kCancellingOrders, kPartialDeleveraging, kBankruptcyTakeover
  std::vector<AccountRiskSnapshot> liquidation_accounts;
};

// Liquidation state machine and inverted-index risk scanner.
//
// Transitions are driven solely by the worst risk ratio across an account's
// positions (and the bankruptcy flag):
// - kHealthy / kWarning may advance to any tier or recover to kHealthy.
// - kCancellingOrders may jump directly to kPartialDeleveraging or
//   kBankruptcyTakeover if a resting order fills and worsens risk, and may
//   recover to kWarning / kHealthy once risk falls below the thresholds.
// - kPartialDeleveraging may escalate to kBankruptcyTakeover, stay while risk
//   remains above liquidation_bps, or step back to kWarning / kHealthy once
//   risk drops below liquidation_bps.
// - kBankruptcyTakeover is terminal until CompleteTakeover() clears it.
//
// Output transitions are deterministic and idempotent for identical inputs;
// repeated evaluation keeps state_changed == false once a state is reached.
class LiquidationEngine {
 public:
  explicit LiquidationEngine(LiquidationConfig config = LiquidationConfig{}) noexcept;

  [[nodiscard]] LiquidationState GetState(AccountId account_id) const noexcept;

  [[nodiscard]] bool CanOpenNewOrder(AccountId account_id) const noexcept;

  [[nodiscard]] AccountRiskSnapshot EvaluateAccount(
      AccountId account_id, Bps worst_risk_ratio_bps,
      bool is_bankrupt = false);

  // Clears the terminal kBankruptcyTakeover state back to kHealthy. Returns
  // true only when the account was in kBankruptcyTakeover.
  [[nodiscard]] bool CompleteTakeover(AccountId account_id) noexcept;

  // Re-evaluates only accounts indexed against symbol_id. Snapshots are
  // computed for all affected accounts before any state is committed, so a
  // missing-market-data or calculation failure leaves states_ untouched.
  [[nodiscard]] ScanResult ScanSymbol(
      SymbolId symbol_id, const PositionLedger& positions,
      const AccountCashLedger& cash_ledger,
      const std::unordered_map<SymbolId, Price>& mark_prices,
      const std::unordered_map<SymbolId, Amount>& contract_multipliers,
      const std::unordered_map<SymbolId, RiskTierTable>& tier_tables);

  [[nodiscard]] std::size_t distressed_account_count() const noexcept {
    return states_.size();
  }
  [[nodiscard]] const LiquidationConfig& config() const noexcept {
    return config_;
  }

  void Reset() noexcept;

 private:
  void SetState(AccountId account_id, LiquidationState state);

  LiquidationConfig config_;
  std::unordered_map<AccountId, LiquidationState> states_;
};

}  // namespace margin
