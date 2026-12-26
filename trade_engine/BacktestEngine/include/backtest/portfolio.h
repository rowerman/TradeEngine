#pragma once

#include <cstdint>
#include <unordered_map>

#include "backtest/events.h"
#include "backtest/fee_and_constraint.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace backtest {

enum class SettlementMode : std::uint8_t {
  kTPlus1 = 0,
  kTPlus0 = 1,
};

struct PortfolioConfig {
  // Fixed-point currency (trading::kPriceScale = 10'000).
  trading::Price initial_cash{0};
  SettlementMode settlement_mode{SettlementMode::kTPlus1};
  bool allow_short{false};
  FeeConfig fee_config{};
};

struct Position {
  // Signed when allow_short == true; >= 0 in long-only mode.
  trading::Qty total_qty{0};
  // Unfrozen shares available to back new sell orders.
  trading::Qty sellable_qty{0};
  // Shares currently frozen by live sell orders.
  trading::Qty frozen_sellable_qty{0};
  // Weighted average entry price (reference only).
  trading::Price avg_cost_px{0};
  // Last mark price (fixed-point).
  trading::Price mark_px{0};
};

// Per-order freeze state, keyed by live order_id, so partial fills, cancels,
// and rejects release exactly what was frozen.
struct OrderFreezeRecord {
  trading::SymbolId symbol{0};
  trading::Side side{trading::Side::kBuy};
  trading::Qty remaining_qty{0};
  // Order limit price, used to reject fills outside the limit.
  trading::Price limit_price{0};
  // Remaining cash frozen for a buy order (0 for sell orders).
  trading::Price frozen_cash{0};
  // Remaining sellable quantity frozen for a sell order (0 for buy orders).
  trading::Qty frozen_sellable_qty{0};
  // Cumulative fee state for this order (reuses F1.4).
  OrderFeeState fee_state{};
};

class SimPortfolio {
 public:
  explicit SimPortfolio(PortfolioConfig config = {});

  trading::Price AvailableCash() const noexcept { return available_cash_; }
  trading::Price FrozenCash() const noexcept { return frozen_cash_; }
  trading::Price TotalCash() const noexcept;

  const Position* FindPosition(trading::SymbolId symbol) const noexcept;
  trading::Qty TotalQty(trading::SymbolId symbol) const noexcept;
  trading::Qty SellableQty(trading::SymbolId symbol) const noexcept;
  trading::Qty FrozenSellableQty(trading::SymbolId symbol) const noexcept;

  // available_cash + frozen_cash + sum(total_qty * mark_px).
  trading::Price TotalEquity() const noexcept;

  const PortfolioConfig& Config() const noexcept { return config_; }

  // Freezes cash (buy) or sellable shares (sell) for a new live order.
  RejectReason ReserveForOrder(trading::OrderId order_id,
                               trading::SymbolId symbol, trading::Side side,
                               trading::Price limit_price,
                               trading::Qty qty);

  // Releases any remaining frozen cash/shares on cancel/reject/terminal order.
  // Returns false when order_id is unknown.
  bool ReleaseOrder(trading::OrderId order_id);

  // Applies a fill (full or partial) against a reserved order and settles
  // cash, fees, position quantity, and share availability. Returns false and
  // leaves the portfolio untouched on invalid fill or overflow.
  bool ApplyFill(trading::OrderId order_id, trading::Price fill_price,
                 trading::Qty fill_qty, FeeBreakdown* fee_out = nullptr);

  // Updates the mark price for an existing position; ignores mark_px <= 0.
  void UpdateMarkPrice(trading::SymbolId symbol,
                       trading::Price mark_px) noexcept;

  // T+1 day roll: all held shares become sellable except those still frozen
  // by live sell orders. Works for both T+1 and T+0 modes.
  void OnPreOpenRoll() noexcept;

  // Verifies cash/short constraints, per-order freeze reconciliation, and the
  // equity identity.
  bool CheckInvariants() const noexcept;

 private:
  PortfolioConfig config_{};
  FeeModel fee_model_{};
  trading::Price available_cash_{0};
  trading::Price frozen_cash_{0};
  std::unordered_map<trading::SymbolId, Position> positions_;
  std::unordered_map<trading::OrderId, OrderFreezeRecord> orders_;
};

}  // namespace backtest
