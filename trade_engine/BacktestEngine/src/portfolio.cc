#include "backtest/portfolio.h"

#include <algorithm>
#include <limits>

namespace backtest {
namespace {

__extension__ using Int128 = __int128;

constexpr Int128 kPriceMax =
    static_cast<Int128>(std::numeric_limits<trading::Price>::max());
constexpr Int128 kPriceMin =
    static_cast<Int128>(std::numeric_limits<trading::Price>::min());
constexpr Int128 kQtyMax =
    static_cast<Int128>(std::numeric_limits<trading::Qty>::max());
constexpr Int128 kQtyMin =
    static_cast<Int128>(std::numeric_limits<trading::Qty>::min());

bool FitsPrice(Int128 value) noexcept {
  return value >= kPriceMin && value <= kPriceMax;
}

bool FitsQty(Int128 value) noexcept {
  return value >= kQtyMin && value <= kQtyMax;
}

trading::Price ClampPrice(Int128 value) noexcept {
  if (value > kPriceMax) {
    return std::numeric_limits<trading::Price>::max();
  }
  if (value < kPriceMin) {
    return std::numeric_limits<trading::Price>::min();
  }
  return static_cast<trading::Price>(value);
}

}  // namespace

SimPortfolio::SimPortfolio(PortfolioConfig config)
    : config_(config),
      fee_model_(config_.fee_config),
      available_cash_(config_.initial_cash) {}

trading::Price SimPortfolio::TotalCash() const noexcept {
  return ClampPrice(static_cast<Int128>(available_cash_) +
                    static_cast<Int128>(frozen_cash_));
}

const Position* SimPortfolio::FindPosition(
    trading::SymbolId symbol) const noexcept {
  const auto it = positions_.find(symbol);
  return it == positions_.end() ? nullptr : &it->second;
}

trading::Qty SimPortfolio::TotalQty(trading::SymbolId symbol) const noexcept {
  const Position* pos = FindPosition(symbol);
  return pos == nullptr ? 0 : pos->total_qty;
}

trading::Qty SimPortfolio::SellableQty(trading::SymbolId symbol) const noexcept {
  const Position* pos = FindPosition(symbol);
  return pos == nullptr ? 0 : pos->sellable_qty;
}

trading::Qty SimPortfolio::FrozenSellableQty(
    trading::SymbolId symbol) const noexcept {
  const Position* pos = FindPosition(symbol);
  return pos == nullptr ? 0 : pos->frozen_sellable_qty;
}

trading::Price SimPortfolio::TotalEquity() const noexcept {
  Int128 total = static_cast<Int128>(available_cash_) +
                 static_cast<Int128>(frozen_cash_);
  for (const auto& entry : positions_) {
    const Position& pos = entry.second;
    total += static_cast<Int128>(pos.total_qty) *
             static_cast<Int128>(pos.mark_px);
  }
  return ClampPrice(total);
}

RejectReason SimPortfolio::ReserveForOrder(
    trading::OrderId order_id, trading::SymbolId symbol, trading::Side side,
    trading::Price limit_price, trading::Qty qty) {
  if (order_id == 0 || limit_price <= 0 || qty <= 0) {
    return RejectReason::kInvalidOrder;
  }
  if (side != trading::Side::kBuy && side != trading::Side::kSell) {
    return RejectReason::kInvalidOrder;
  }
  if (orders_.find(order_id) != orders_.end()) {
    return RejectReason::kInvalidOrder;
  }

  OrderFreezeRecord record{};
  record.symbol = symbol;
  record.side = side;
  record.remaining_qty = qty;
  record.limit_price = limit_price;

  if (side == trading::Side::kBuy) {
    const Int128 notional =
        static_cast<Int128>(limit_price) * static_cast<Int128>(qty);
    if (!FitsPrice(notional)) {
      return RejectReason::kInvalidOrder;
    }
    const std::optional<trading::Price> estimated_fee =
        fee_model_.EstimateBuyFee(limit_price, qty);
    if (!estimated_fee.has_value()) {
      return RejectReason::kInvalidOrder;
    }
    const Int128 needed = notional + static_cast<Int128>(*estimated_fee);
    if (!FitsPrice(needed)) {
      return RejectReason::kInvalidOrder;
    }
    if (static_cast<Int128>(available_cash_) < needed) {
      return RejectReason::kInsufficientCash;
    }
    const Int128 new_frozen =
        static_cast<Int128>(frozen_cash_) + needed;
    if (!FitsPrice(new_frozen)) {
      return RejectReason::kInvalidOrder;
    }
    available_cash_ -= static_cast<trading::Price>(needed);
    frozen_cash_ = static_cast<trading::Price>(new_frozen);
    record.frozen_cash = static_cast<trading::Price>(needed);
    orders_.emplace(order_id, record);
    return RejectReason::kNone;
  }

  // Sell order: long-only requires full sellable backing; short-enabled
  // freezes as much sellable stock as is available (the remainder opens a
  // short position without cash/fee margin in v1).
  const auto pos_it = positions_.find(symbol);
  const trading::Qty sellable =
      pos_it == positions_.end() ? 0 : pos_it->second.sellable_qty;
  trading::Qty freeze = 0;
  if (!config_.allow_short) {
    if (sellable < qty) {
      return RejectReason::kInsufficientSellable;
    }
    freeze = qty;
  } else {
    freeze = sellable > 0 ? (qty < sellable ? qty : sellable) : 0;
  }

  if (freeze > 0) {
    Position& pos = pos_it->second;
    const Int128 new_frozen =
        static_cast<Int128>(pos.frozen_sellable_qty) + freeze;
    if (!FitsQty(new_frozen)) {
      return RejectReason::kInvalidOrder;
    }
    pos.sellable_qty -= freeze;
    pos.frozen_sellable_qty = static_cast<trading::Qty>(new_frozen);
  }
  record.frozen_sellable_qty = freeze;
  orders_.emplace(order_id, record);
  return RejectReason::kNone;
}

bool SimPortfolio::ReleaseOrder(trading::OrderId order_id) {
  const auto it = orders_.find(order_id);
  if (it == orders_.end()) {
    return false;
  }
  const OrderFreezeRecord& record = it->second;
  if (record.side == trading::Side::kBuy) {
    const Int128 new_available =
        static_cast<Int128>(available_cash_) +
        static_cast<Int128>(record.frozen_cash);
    const Int128 new_frozen =
        static_cast<Int128>(frozen_cash_) -
        static_cast<Int128>(record.frozen_cash);
    if (!FitsPrice(new_available) || !FitsPrice(new_frozen) ||
        new_frozen < 0) {
      return false;
    }
    available_cash_ = static_cast<trading::Price>(new_available);
    frozen_cash_ = static_cast<trading::Price>(new_frozen);
  } else if (record.frozen_sellable_qty > 0) {
    const auto pos_it = positions_.find(record.symbol);
    if (pos_it == positions_.end()) {
      return false;
    }
    Position& pos = pos_it->second;
    const Int128 new_frozen =
        static_cast<Int128>(pos.frozen_sellable_qty) -
        static_cast<Int128>(record.frozen_sellable_qty);
    if (new_frozen < 0) {
      return false;
    }
    const Int128 total = static_cast<Int128>(pos.total_qty);
    const Int128 max_sellable =
        (total > 0 ? total : 0) - new_frozen;
    const Int128 headroom =
        (max_sellable > 0 ? max_sellable : 0) -
        static_cast<Int128>(pos.sellable_qty);
    Int128 restore = static_cast<Int128>(record.frozen_sellable_qty);
    if (headroom <= 0) {
      restore = 0;
    } else if (restore > headroom) {
      restore = headroom;
    }
    const Int128 new_sellable =
        static_cast<Int128>(pos.sellable_qty) + restore;
    if (!FitsQty(new_sellable) || !FitsQty(new_frozen)) {
      return false;
    }
    pos.sellable_qty = static_cast<trading::Qty>(new_sellable);
    pos.frozen_sellable_qty = static_cast<trading::Qty>(new_frozen);
  }
  orders_.erase(it);
  return true;
}

bool SimPortfolio::ApplyFill(trading::OrderId order_id,
                             trading::Price fill_price, trading::Qty fill_qty,
                             FeeBreakdown* fee_out) {
  if (fill_price <= 0 || fill_qty <= 0) {
    return false;
  }
  const auto order_it = orders_.find(order_id);
  if (order_it == orders_.end()) {
    return false;
  }
  OrderFreezeRecord& record = order_it->second;
  if (fill_qty > record.remaining_qty) {
    return false;
  }
  if (record.side == trading::Side::kBuy &&
      fill_price > record.limit_price) {
    return false;
  }
  if (record.side == trading::Side::kSell &&
      fill_price < record.limit_price) {
    return false;
  }

  OrderFeeState next_fee_state = record.fee_state;
  FeeBreakdown fee{};
  if (!fee_model_.ComputeIncrementalFee(record.side, fill_price, fill_qty,
                                        &next_fee_state, &fee)) {
    return false;
  }

  const Int128 notional =
      static_cast<Int128>(fill_price) * static_cast<Int128>(fill_qty);
  const Int128 total_fee = static_cast<Int128>(fee.commission) +
                           static_cast<Int128>(fee.stamp_tax) +
                           static_cast<Int128>(fee.transfer_fee);

  const auto pos_it = positions_.find(record.symbol);
  Position* const existing_pos =
      pos_it == positions_.end() ? nullptr : &pos_it->second;
  const trading::Qty old_total =
      existing_pos == nullptr ? 0 : existing_pos->total_qty;

  Int128 released_frozen_cash = 0;
  trading::Qty released_frozen_sellable = 0;

  if (record.side == trading::Side::kBuy) {
    const Int128 new_total =
        static_cast<Int128>(old_total) + static_cast<Int128>(fill_qty);
    if (!FitsQty(new_total)) {
      return false;
    }
    const trading::Qty old_sellable =
        existing_pos == nullptr ? 0 : existing_pos->sellable_qty;
    const trading::Qty add_sellable =
        config_.settlement_mode == SettlementMode::kTPlus0 ? fill_qty : 0;
    if (!FitsQty(static_cast<Int128>(old_sellable) + add_sellable)) {
      return false;
    }

    Int128 released = 0;
    if (fill_qty == record.remaining_qty) {
      released = static_cast<Int128>(record.frozen_cash);
    } else {
      released = static_cast<Int128>(record.frozen_cash) *
                 static_cast<Int128>(fill_qty) /
                 static_cast<Int128>(record.remaining_qty);
      if (released > static_cast<Int128>(record.frozen_cash)) {
        released = static_cast<Int128>(record.frozen_cash);
      }
    }
    if (released < 0) {
      return false;
    }

    const Int128 actual_cost = notional + total_fee;
    if (static_cast<Int128>(available_cash_) + released < actual_cost) {
      // Front-loaded fees (e.g. minimum commission on the first partial fill)
      // can exceed the proportional release; top up from this order's frozen
      // cash so available_cash never dips negative in long-only mode.
      const Int128 needed_release =
          actual_cost - static_cast<Int128>(available_cash_);
      if (needed_release <= static_cast<Int128>(record.frozen_cash)) {
        if (needed_release > released) {
          released = needed_release;
        }
      }
    }
    if (released > static_cast<Int128>(record.frozen_cash)) {
      return false;
    }
    const Int128 new_available =
        static_cast<Int128>(available_cash_) + released - actual_cost;
    if (!FitsPrice(new_available)) {
      return false;
    }
    if (!config_.allow_short && new_available < 0) {
      return false;
    }

    available_cash_ = static_cast<trading::Price>(new_available);
    frozen_cash_ -= static_cast<trading::Price>(released);
    released_frozen_cash = released;

    Position& pos =
        existing_pos != nullptr ? *existing_pos : positions_[record.symbol];
    if (new_total == 0) {
      pos.avg_cost_px = 0;
    } else if (old_total >= 0 && new_total > 0) {
      const Int128 weighted =
          static_cast<Int128>(old_total) *
              static_cast<Int128>(pos.avg_cost_px) +
          static_cast<Int128>(fill_qty) *
              static_cast<Int128>(fill_price);
      pos.avg_cost_px = static_cast<trading::Price>(weighted / new_total);
    } else if (old_total < 0 && new_total > 0) {
      pos.avg_cost_px = fill_price;
    }
    pos.total_qty = static_cast<trading::Qty>(new_total);
    if (config_.settlement_mode == SettlementMode::kTPlus0) {
      pos.sellable_qty += fill_qty;
    }
    if (old_total == 0 || pos.mark_px == 0) {
      pos.mark_px = fill_price;
    }
  } else {
    const Int128 new_total =
        static_cast<Int128>(old_total) - static_cast<Int128>(fill_qty);
    if (!FitsQty(new_total)) {
      return false;
    }
    if (!config_.allow_short && new_total < 0) {
      return false;
    }

    const trading::Qty released =
        std::min(record.frozen_sellable_qty, fill_qty);
    if (released < 0) {
      return false;
    }
    const trading::Qty old_frozen_sellable =
        existing_pos == nullptr ? 0 : existing_pos->frozen_sellable_qty;
    if (released > static_cast<Int128>(old_frozen_sellable)) {
      return false;
    }

    const Int128 proceeds = notional - total_fee;
    const Int128 new_available =
        static_cast<Int128>(available_cash_) + proceeds;
    if (!FitsPrice(new_available)) {
      return false;
    }
    if (!config_.allow_short && new_available < 0) {
      return false;
    }

    available_cash_ = static_cast<trading::Price>(new_available);
    released_frozen_sellable = static_cast<trading::Qty>(released);

    Position& pos =
        existing_pos != nullptr ? *existing_pos : positions_[record.symbol];
    if (new_total == 0) {
      pos.avg_cost_px = 0;
    } else if (old_total <= 0 && new_total < 0) {
      const Int128 old_abs = old_total == 0
                                 ? 0
                                 : -static_cast<Int128>(old_total);
      const Int128 new_abs = -new_total;
      const Int128 weighted =
          old_abs * static_cast<Int128>(pos.avg_cost_px) +
          static_cast<Int128>(fill_qty) *
              static_cast<Int128>(fill_price);
      pos.avg_cost_px = static_cast<trading::Price>(weighted / new_abs);
    } else if (old_total > 0 && new_total < 0) {
      pos.avg_cost_px = fill_price;
    }
    pos.total_qty = static_cast<trading::Qty>(new_total);
    pos.frozen_sellable_qty =
        static_cast<trading::Qty>(static_cast<Int128>(old_frozen_sellable) -
                                  released);
    if (old_total == 0 || pos.mark_px == 0) {
      pos.mark_px = fill_price;
    }
  }

  record.fee_state = next_fee_state;
  record.remaining_qty -= fill_qty;
  if (record.side == trading::Side::kBuy) {
    record.frozen_cash -= static_cast<trading::Price>(released_frozen_cash);
  } else {
    record.frozen_sellable_qty -= released_frozen_sellable;
  }
  if (record.remaining_qty == 0) {
    orders_.erase(order_it);
  }
  if (fee_out != nullptr) {
    *fee_out = fee;
  }
  return true;
}

void SimPortfolio::UpdateMarkPrice(trading::SymbolId symbol,
                                   trading::Price mark_px) noexcept {
  if (mark_px <= 0) {
    return;
  }
  const auto it = positions_.find(symbol);
  if (it != positions_.end()) {
    it->second.mark_px = mark_px;
  }
}

void SimPortfolio::OnPreOpenRoll() noexcept {
  for (auto& entry : positions_) {
    Position& pos = entry.second;
    const Int128 sellable =
        static_cast<Int128>(pos.total_qty) -
        static_cast<Int128>(pos.frozen_sellable_qty);
    pos.sellable_qty =
        sellable > 0 ? static_cast<trading::Qty>(sellable) : 0;
  }
}

bool SimPortfolio::CheckInvariants() const noexcept {
  if (!config_.allow_short && available_cash_ < 0) {
    return false;
  }
  if (frozen_cash_ < 0) {
    return false;
  }

  const Int128 cash_sum = static_cast<Int128>(available_cash_) +
                          static_cast<Int128>(frozen_cash_);
  if (!FitsPrice(cash_sum)) {
    return false;
  }
  if (TotalCash() != static_cast<trading::Price>(cash_sum)) {
    return false;
  }

  Int128 order_frozen_cash = 0;
  std::unordered_map<trading::SymbolId, Int128> order_frozen_sellable;
  for (const auto& entry : orders_) {
    const OrderFreezeRecord& record = entry.second;
    if (record.remaining_qty <= 0) {
      return false;
    }
    if (record.frozen_cash < 0 || record.frozen_sellable_qty < 0) {
      return false;
    }
    if (record.side == trading::Side::kBuy) {
      if (record.frozen_sellable_qty != 0) {
        return false;
      }
      order_frozen_cash += static_cast<Int128>(record.frozen_cash);
    } else if (record.side == trading::Side::kSell) {
      if (record.frozen_cash != 0) {
        return false;
      }
      order_frozen_sellable[record.symbol] +=
          static_cast<Int128>(record.frozen_sellable_qty);
    } else {
      return false;
    }
  }
  if (order_frozen_cash != static_cast<Int128>(frozen_cash_)) {
    return false;
  }

  Int128 equity = cash_sum;
  for (const auto& entry : positions_) {
    const trading::SymbolId symbol = entry.first;
    const Position& pos = entry.second;
    if (pos.frozen_sellable_qty < 0 || pos.sellable_qty < 0) {
      return false;
    }
    if (pos.mark_px < 0) {
      return false;
    }
    if (pos.avg_cost_px < 0) {
      return false;
    }
    if (!config_.allow_short) {
      if (pos.total_qty < 0) {
        return false;
      }
      if (static_cast<Int128>(pos.sellable_qty) +
              static_cast<Int128>(pos.frozen_sellable_qty) >
          static_cast<Int128>(pos.total_qty)) {
        return false;
      }
    }
    const auto frozen_it = order_frozen_sellable.find(symbol);
    const Int128 order_sellable = frozen_it == order_frozen_sellable.end()
                                      ? 0
                                      : frozen_it->second;
    if (order_sellable != static_cast<Int128>(pos.frozen_sellable_qty)) {
      return false;
    }
    equity += static_cast<Int128>(pos.total_qty) *
              static_cast<Int128>(pos.mark_px);
  }
  for (const auto& entry : order_frozen_sellable) {
    if (entry.second != 0 && positions_.find(entry.first) == positions_.end()) {
      return false;
    }
  }
  if (!FitsPrice(equity)) {
    return false;
  }
  return TotalEquity() == static_cast<trading::Price>(equity);
}

}  // namespace backtest
