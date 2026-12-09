#include "riskgate/account/account_context.h"

#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace riskgate {
namespace {

__extension__ typedef __int128 WideInt;
constexpr std::int64_t kFeeDenominator = 1'000'000;

bool CalculateNotional(trading::Price price,
                       trading::Qty qty,
                       std::int64_t* notional) {
  const WideInt value = static_cast<WideInt>(price) * qty;
  if (value > std::numeric_limits<std::int64_t>::max()) {
    return false;
  }
  *notional = static_cast<std::int64_t>(value);
  return true;
}

bool CalculateEstimatedFee(trading::Price price,
                           trading::Qty qty,
                           std::uint32_t fee_rate_ppm,
                           std::int64_t* estimated_fee) {
  std::int64_t notional = 0;
  if (!CalculateNotional(price, qty, &notional)) {
    return false;
  }
  const WideInt fee =
      (static_cast<WideInt>(notional) * fee_rate_ppm +
       kFeeDenominator - 1) /
      kFeeDenominator;
  if (fee > std::numeric_limits<std::int64_t>::max()) {
    return false;
  }
  *estimated_fee = static_cast<std::int64_t>(fee);
  return true;
}

bool CalculateFrozenBuyCash(trading::Price freeze_price,
                            trading::Qty leaves_qty,
                            std::uint32_t fee_rate_ppm,
                            std::int64_t* estimated_fee,
                            std::int64_t* frozen_cash) {
  std::int64_t notional = 0;
  if (!CalculateNotional(freeze_price, leaves_qty, &notional) ||
      !CalculateEstimatedFee(freeze_price, leaves_qty, fee_rate_ppm,
                             estimated_fee)) {
    return false;
  }
  if (notional >
      std::numeric_limits<std::int64_t>::max() - *estimated_fee) {
    return false;
  }
  *frozen_cash = notional + *estimated_fee;
  return true;
}

bool AddQty(trading::Qty value, trading::Qty* total) {
  if (*total > std::numeric_limits<trading::Qty>::max() - value) {
    return false;
  }
  *total += value;
  return true;
}

bool AddCash(std::int64_t value, std::int64_t* total) {
  if (*total > std::numeric_limits<std::int64_t>::max() - value) {
    return false;
  }
  *total += value;
  return true;
}

}  // namespace

std::optional<AccountContext> AccountContext::FromInitialState(
    const AccountInitialState& state) {
  if (state.account_id == 0 || state.available_cash < 0 ||
      state.frozen_cash < 0 ||
      state.available_cash >
          std::numeric_limits<std::int64_t>::max() -
              state.frozen_cash) {
    return std::nullopt;
  }

  std::unordered_map<trading::SymbolId, PositionBalance> positions;
  positions.reserve(state.positions.size());
  // 持仓先完整校验并暂存，失败时不触碰账户。
  for (const PositionInitialState& position : state.positions) {
    if (position.symbol_id == 0 || position.available_qty < 0 ||
        position.frozen_qty < 0 ||
        position.available_qty >
            std::numeric_limits<trading::Qty>::max() -
                position.frozen_qty ||
        !positions
             .emplace(position.symbol_id,
                      PositionBalance{
                          .available_qty = position.available_qty,
                          .frozen_qty = position.frozen_qty,
                      })
             .second) {
      return std::nullopt;
    }
  }

  std::unordered_map<trading::SymbolId, trading::Qty>
      sell_frozen_positions;
  sell_frozen_positions.reserve(state.positions.size());
  std::unordered_set<trading::OrderId> order_ids;
  order_ids.reserve(state.active_orders.size());
  std::unordered_map<trading::OrderId, OrderFreezeRecord> orders;
  orders.reserve(state.active_orders.size());
  std::int64_t total_frozen_cash = 0;
  // 活跃订单必须能完整解释快照中的冻结资金和冻结持仓。
  for (const OrderFreezeRecord& record : state.active_orders) {
    if (record.order_id == 0 || record.symbol_id == 0 ||
        record.orig_qty <= 0 || record.leaves_qty <= 0 ||
        record.leaves_qty > record.orig_qty ||
        !record.fee_terms.IsValid() ||
        !order_ids.insert(record.order_id).second) {
      return std::nullopt;
    }

    if (record.side == trading::Side::kBuy) {
      std::int64_t estimated_fee = 0;
      std::int64_t frozen_cash = 0;
      if (record.orig_freeze_price <= 0 ||
          !CalculateFrozenBuyCash(
              record.orig_freeze_price, record.leaves_qty,
              record.fee_terms.ConservativeFeeRatePpm(),
              &estimated_fee, &frozen_cash) ||
          estimated_fee != record.estimated_fee ||
          !AddCash(frozen_cash, &total_frozen_cash)) {
        return std::nullopt;
      }
    } else if (record.side == trading::Side::kSell) {
      if (record.orig_freeze_price != 0 ||
          record.estimated_fee != 0 ||
          !AddQty(
              record.leaves_qty,
              &sell_frozen_positions[record.symbol_id])) {
        return std::nullopt;
      }
    } else {
      return std::nullopt;
    }
    orders.emplace(record.order_id, record);
  }

  // 冻结总额由订单逐笔重算，不接受无订单来源的冻结。
  if (total_frozen_cash != state.frozen_cash) {
    return std::nullopt;
  }
  for (const auto& [symbol_id, position] : positions) {
    const auto sell_frozen = sell_frozen_positions.find(symbol_id);
    const trading::Qty expected_frozen =
        sell_frozen == sell_frozen_positions.end()
            ? 0
            : sell_frozen->second;
    if (position.frozen_qty != expected_frozen) {
      return std::nullopt;
    }
  }
  for (const auto& [symbol_id, frozen_qty] : sell_frozen_positions) {
    const auto position = positions.find(symbol_id);
    if (frozen_qty > 0 &&
        (position == positions.end() ||
         position->second.frozen_qty != frozen_qty)) {
      return std::nullopt;
    }
  }

  AccountContext context(state.account_id, state.available_cash);
  context.balance.frozen_cash_ = state.frozen_cash;
  context.balance.positions_ = std::move(positions);
  context.balance.active_orders_ = std::move(orders);
  return context;
}

AccountEventStatus AccountContext::ApplyTrade(
    const trading::TradeEvent& event,
    trading::Side account_side) {
  if (account_side != trading::Side::kBuy &&
      account_side != trading::Side::kSell) {
    return AccountEventStatus::kInvalidEvent;
  }
  if (event.symbol_id == 0 || event.exec_price <= 0 ||
      event.exec_qty <= 0) {
    return AccountEventStatus::kInvalidEvent;
  }

  const trading::AccountId event_account =
      account_side == trading::Side::kBuy ? event.BuyerAccountId()
                                          : event.SellerAccountId();
  const trading::OrderId order_id =
      account_side == trading::Side::kBuy ? event.BuyerOrderId()
                                          : event.SellerOrderId();
  const bool is_taker = account_side == event.aggressor_side;
  const trading::Qty event_leaves =
      is_taker ? event.taker_leaves_qty : event.maker_leaves_qty;
  if (event_account != account_id_ || order_id == 0) {
    return AccountEventStatus::kInvalidEvent;
  }

  const auto order = balance.active_orders_.find(order_id);
  if (order == balance.active_orders_.end()) {
    return AccountEventStatus::kUnknownOrder;
  }
  OrderFreezeRecord& record = order->second;
  if (record.symbol_id != event.symbol_id ||
      record.side != account_side || event.exec_qty > record.leaves_qty ||
      record.leaves_qty - event.exec_qty != event_leaves) {
    return AccountEventStatus::kInvalidEvent;
  }
  if (account_side == trading::Side::kBuy &&
      event.exec_price > record.orig_freeze_price) {
    return AccountEventStatus::kInconsistentState;
  }

  const trading::Qty new_leaves =
      record.leaves_qty - event.exec_qty;
  const std::uint32_t conservative_fee_rate_ppm =
      record.fee_terms.ConservativeFeeRatePpm();
  const std::uint32_t executed_fee_rate_ppm =
      is_taker ? record.fee_terms.taker_fee_rate_ppm
               : record.fee_terms.maker_fee_rate_ppm;
  if (account_side == trading::Side::kBuy) {
    std::int64_t old_fee = 0;
    std::int64_t old_frozen_cash = 0;
    std::int64_t new_fee = 0;
    std::int64_t new_frozen_cash = 0;
    std::int64_t exec_notional = 0;
    std::int64_t exec_fee = 0;
    if (!CalculateFrozenBuyCash(
            record.orig_freeze_price, record.leaves_qty,
            conservative_fee_rate_ppm, &old_fee, &old_frozen_cash) ||
        !CalculateFrozenBuyCash(
            record.orig_freeze_price, new_leaves,
            conservative_fee_rate_ppm, &new_fee, &new_frozen_cash) ||
        !CalculateNotional(event.exec_price, event.exec_qty,
                           &exec_notional) ||
        !CalculateEstimatedFee(event.exec_price, event.exec_qty,
                               executed_fee_rate_ppm, &exec_fee)) {
      return AccountEventStatus::kOverflow;
    }

    // 释放原冻结额，返还冻结价与成交价之间的差额及剩余预估手续费。
    const std::int64_t released_cash =
        old_frozen_cash - new_frozen_cash;
    if (exec_notional >
        std::numeric_limits<std::int64_t>::max() - exec_fee) {
      return AccountEventStatus::kOverflow;
    }
    const std::int64_t exec_cost = exec_notional + exec_fee;
    if (released_cash < exec_cost ||
        balance.frozen_cash_ < released_cash) {
      return AccountEventStatus::kInconsistentState;
    }
    const std::int64_t refund = released_cash - exec_cost;
    if (balance.available_cash_ >
        std::numeric_limits<std::int64_t>::max() - refund) {
      return AccountEventStatus::kOverflow;
    }

    const auto position = balance.positions_.find(event.symbol_id);
    const trading::Qty available_position =
        position == balance.positions_.end()
            ? 0
            : position->second.available_qty;
    if (available_position >
        std::numeric_limits<trading::Qty>::max() - event.exec_qty) {
      return AccountEventStatus::kOverflow;
    }

    balance.available_cash_ += refund;
    balance.frozen_cash_ -= released_cash;
    balance.positions_[event.symbol_id].available_qty += event.exec_qty;
    record.leaves_qty = new_leaves;
    record.estimated_fee = new_fee;
  } else {
    std::int64_t exec_notional = 0;
    std::int64_t exec_fee = 0;
    if (!CalculateNotional(event.exec_price, event.exec_qty,
                           &exec_notional) ||
        !CalculateEstimatedFee(event.exec_price, event.exec_qty,
                               executed_fee_rate_ppm, &exec_fee)) {
      return AccountEventStatus::kOverflow;
    }
    if (exec_notional < exec_fee) {
      return AccountEventStatus::kInconsistentState;
    }
    const std::int64_t net_proceeds = exec_notional - exec_fee;
    if (balance.available_cash_ >
        std::numeric_limits<std::int64_t>::max() - net_proceeds) {
      return AccountEventStatus::kOverflow;
    }

    const auto position = balance.positions_.find(event.symbol_id);
    if (position == balance.positions_.end() ||
        position->second.frozen_qty < event.exec_qty) {
      return AccountEventStatus::kInconsistentState;
    }

    balance.available_cash_ += net_proceeds;
    position->second.frozen_qty -= event.exec_qty;
    record.leaves_qty = new_leaves;
  }

  if (new_leaves == 0) {
    balance.active_orders_.erase(order);
  }
  return AccountEventStatus::kOk;
}

AccountEventStatus AccountContext::ApplyCanceled(
    const trading::OrderCanceledEvent& event) {
  if (event.account_id != account_id_ || event.order_id == 0 ||
      event.symbol_id == 0 || event.canceled_qty <= 0) {
    return AccountEventStatus::kInvalidEvent;
  }

  const auto order = balance.active_orders_.find(event.order_id);
  if (order == balance.active_orders_.end()) {
    return AccountEventStatus::kUnknownOrder;
  }
  OrderFreezeRecord& record = order->second;
  if (record.symbol_id != event.symbol_id ||
      record.side != event.side ||
      event.canceled_qty > record.leaves_qty) {
    return AccountEventStatus::kInvalidEvent;
  }

  const trading::Qty new_leaves =
      record.leaves_qty - event.canceled_qty;
  const std::uint32_t conservative_fee_rate_ppm =
      record.fee_terms.ConservativeFeeRatePpm();
  if (record.side == trading::Side::kBuy) {
    std::int64_t old_fee = 0;
    std::int64_t old_frozen_cash = 0;
    std::int64_t new_fee = 0;
    std::int64_t new_frozen_cash = 0;
    if (!CalculateFrozenBuyCash(
            record.orig_freeze_price, record.leaves_qty,
            conservative_fee_rate_ppm, &old_fee, &old_frozen_cash) ||
        !CalculateFrozenBuyCash(
            record.orig_freeze_price, new_leaves,
            conservative_fee_rate_ppm, &new_fee, &new_frozen_cash)) {
      return AccountEventStatus::kOverflow;
    }

    // 撤单只释放未成交部分，不产生实际成交费用。
    const std::int64_t released_cash =
        old_frozen_cash - new_frozen_cash;
    if (balance.frozen_cash_ < released_cash) {
      return AccountEventStatus::kInconsistentState;
    }
    if (balance.available_cash_ >
        std::numeric_limits<std::int64_t>::max() - released_cash) {
      return AccountEventStatus::kOverflow;
    }

    balance.available_cash_ += released_cash;
    balance.frozen_cash_ -= released_cash;
    record.leaves_qty = new_leaves;
    record.estimated_fee = new_fee;
  } else {
    const auto position = balance.positions_.find(event.symbol_id);
    if (position == balance.positions_.end() ||
        position->second.frozen_qty < event.canceled_qty) {
      return AccountEventStatus::kInconsistentState;
    }
    if (position->second.available_qty >
        std::numeric_limits<trading::Qty>::max() -
            event.canceled_qty) {
      return AccountEventStatus::kOverflow;
    }

    position->second.frozen_qty -= event.canceled_qty;
    position->second.available_qty += event.canceled_qty;
    record.leaves_qty = new_leaves;
  }

  if (new_leaves == 0) {
    balance.active_orders_.erase(order);
  }
  return AccountEventStatus::kOk;
}

}  // namespace riskgate
