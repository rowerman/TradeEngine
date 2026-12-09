#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>

#include "riskgate/common/risk_config.h"
#include "riskgate/rules/concepts.h"
#include "trading_common/events.h"

namespace riskgate {

struct PositionBalance {
  trading::Qty available_qty{0};
  trading::Qty frozen_qty{0};
};

struct OrderFreezeRecord {
  trading::OrderId order_id{0};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  trading::Price orig_freeze_price{0};
  trading::Qty orig_qty{0};
  trading::Qty leaves_qty{0};
  trading::OrderFeeTerms fee_terms;
  std::int64_t estimated_fee{0};
};

enum class BalanceFreezeStatus {
  kOk,
  kInsufficientFunds,
  kInsufficientPosition,
  kDuplicateOrder,
  kInvalidOrder,
  kOverflow,
};

class AccountContext;

// 单个账户的可用/冻结资金、持仓和订单冻结记录。
class BalanceState {
 public:
  explicit BalanceState(std::int64_t available_cash = 0)
      : available_cash_(available_cash) {}

  bool SetAvailableCash(std::int64_t available_cash) {
    if (available_cash < 0) {
      return false;
    }
    available_cash_ = available_cash;
    return true;
  }

  bool SetAvailablePosition(trading::SymbolId symbol_id,
                            trading::Qty available_qty) {
    if (available_qty < 0) {
      return false;
    }
    positions_[symbol_id].available_qty = available_qty;
    return true;
  }

  std::int64_t AvailableCash() const noexcept { return available_cash_; }
  std::int64_t FrozenCash() const noexcept { return frozen_cash_; }

  trading::Qty AvailablePosition(trading::SymbolId symbol_id) const {
    const auto position = positions_.find(symbol_id);
    return position == positions_.end()
               ? 0
               : position->second.available_qty;
  }

  trading::Qty FrozenPosition(trading::SymbolId symbol_id) const {
    const auto position = positions_.find(symbol_id);
    return position == positions_.end()
               ? 0
               : position->second.frozen_qty;
  }

  const OrderFreezeRecord* FindFreezeRecord(
      trading::OrderId order_id) const {
    const auto record = active_orders_.find(order_id);
    return record == active_orders_.end() ? nullptr : &record->second;
  }

  std::size_t ActiveOrderCount() const noexcept {
    return active_orders_.size();
  }

  BalanceFreezeStatus FreezeBuy(
      trading::OrderId order_id,
      trading::SymbolId symbol_id,
      trading::Price freeze_price,
      trading::Qty qty,
      const trading::OrderFeeTerms& fee_terms,
      std::int64_t* frozen_amount) {
    if (frozen_amount == nullptr || freeze_price <= 0 || qty <= 0 ||
        !fee_terms.IsValid()) {
      return BalanceFreezeStatus::kInvalidOrder;
    }
    if (active_orders_.contains(order_id)) {
      return BalanceFreezeStatus::kDuplicateOrder;
    }

    std::int64_t estimated_fee = 0;
    std::int64_t required_cash = 0;
    const BalanceFreezeStatus calculation = CalculateBuyFreeze(
        freeze_price, qty, fee_terms.ConservativeFeeRatePpm(),
        &estimated_fee,
        &required_cash);
    if (calculation != BalanceFreezeStatus::kOk) {
      return calculation;
    }
    if (available_cash_ < required_cash) {
      return BalanceFreezeStatus::kInsufficientFunds;
    }
    if (frozen_cash_ >
        std::numeric_limits<std::int64_t>::max() - required_cash) {
      return BalanceFreezeStatus::kOverflow;
    }

    available_cash_ -= required_cash;
    frozen_cash_ += required_cash;
    active_orders_.emplace(
        order_id,
        OrderFreezeRecord{
            .order_id = order_id,
            .symbol_id = symbol_id,
            .side = trading::Side::kBuy,
            .orig_freeze_price = freeze_price,
            .orig_qty = qty,
            .leaves_qty = qty,
            .fee_terms = fee_terms,
            .estimated_fee = estimated_fee,
        });
    *frozen_amount = required_cash;
    return BalanceFreezeStatus::kOk;
  }

  BalanceFreezeStatus FreezeSell(trading::OrderId order_id,
                                 trading::SymbolId symbol_id,
                                 trading::Qty qty,
                                 const trading::OrderFeeTerms& fee_terms = {}) {
    if (qty <= 0 || !fee_terms.IsValid()) {
      return BalanceFreezeStatus::kInvalidOrder;
    }
    if (active_orders_.contains(order_id)) {
      return BalanceFreezeStatus::kDuplicateOrder;
    }

    const auto position_it = positions_.find(symbol_id);
    if (position_it == positions_.end() ||
        position_it->second.available_qty < qty) {
      return BalanceFreezeStatus::kInsufficientPosition;
    }
    PositionBalance& position = position_it->second;
    if (position.frozen_qty >
        std::numeric_limits<trading::Qty>::max() - qty) {
      return BalanceFreezeStatus::kOverflow;
    }

    position.available_qty -= qty;
    position.frozen_qty += qty;
    active_orders_.emplace(
        order_id,
        OrderFreezeRecord{
            .order_id = order_id,
            .symbol_id = symbol_id,
            .side = trading::Side::kSell,
            .orig_freeze_price = 0,
            .orig_qty = qty,
            .leaves_qty = qty,
            .fee_terms = fee_terms,
            .estimated_fee = 0,
        });
    return BalanceFreezeStatus::kOk;
  }

 private:
  static BalanceFreezeStatus CalculateBuyFreeze(
      trading::Price freeze_price,
      trading::Qty qty,
      std::uint32_t est_fee_rate_ppm,
      std::int64_t* estimated_fee,
      std::int64_t* required_cash) {
    __extension__ typedef __int128 WideInt;
    const WideInt notional =
        static_cast<WideInt>(freeze_price) * qty;
    if (notional > std::numeric_limits<std::int64_t>::max()) {
      return BalanceFreezeStatus::kOverflow;
    }

    const WideInt fee =
        (notional * est_fee_rate_ppm + 999'999) / 1'000'000;
    const WideInt total = notional + fee;
    if (total > std::numeric_limits<std::int64_t>::max()) {
      return BalanceFreezeStatus::kOverflow;
    }

    *estimated_fee = static_cast<std::int64_t>(fee);
    *required_cash = static_cast<std::int64_t>(total);
    return BalanceFreezeStatus::kOk;
  }

  friend class AccountContext;

  std::int64_t available_cash_{0};
  std::int64_t frozen_cash_{0};
  std::unordered_map<trading::SymbolId, PositionBalance> positions_;
  std::unordered_map<trading::OrderId, OrderFreezeRecord> active_orders_;
};

template <typename Context>
concept BalanceContext = requires(
    Context& context,
    trading::OrderId order_id,
    trading::SymbolId symbol_id,
    trading::Price price,
    trading::Qty qty,
    const trading::OrderFeeTerms& fee_terms,
    std::int64_t* amount) {
  {
    context.balance.FreezeBuy(
        order_id, symbol_id, price, qty, fee_terms, amount)
  } -> std::same_as<BalanceFreezeStatus>;
  {
    context.balance.FreezeSell(order_id, symbol_id, qty, fee_terms)
  } -> std::same_as<BalanceFreezeStatus>;
};

// 在账户内存状态中预冻结买单资金或卖单持仓。
class BalanceRule {
 public:
  template <BalanceContext Context>
  trading::RiskDecision Check(
      const trading::RiskOrderRequest& request,
      Context& context,
      const RiskConfig& config) const {
    const trading::OrderCommand& command = request.command;
    if (command.cmd_type == trading::CmdType::kCancelOrder) {
      return MakePassDecision(command);
    }
    if (command.cmd_type != trading::CmdType::kNewOrder) {
      return MakeRejectDecision(
          command, trading::RejectReason::kInvalidOrder);
    }
    if (!request.fee_terms.IsValid()) {
      return MakeRejectDecision(
          command, trading::RejectReason::kInvalidOrder);
    }

    if (command.side == trading::Side::kSell) {
      const BalanceFreezeStatus status = context.balance.FreezeSell(
          command.order_id, command.symbol_id, command.qty,
          request.fee_terms);
      if (status != BalanceFreezeStatus::kOk) {
        return MakeFreezeReject(command, status);
      }
      trading::RiskDecision decision = MakePassDecision(command);
      decision.risk_price = command.price;
      return decision;
    }

    trading::Price freeze_price = command.price;
    if (command.order_type == trading::OrderType::kMarket) {
      const auto symbol = config.symbol_limits.find(command.symbol_id);
      if (symbol == config.symbol_limits.end() ||
          symbol->second.upper_limit_price <= 0) {
        return MakeRejectDecision(
            command, trading::RejectReason::kPriceOutsideLimit);
      }
      freeze_price = symbol->second.upper_limit_price;
    }

    std::int64_t frozen_amount = 0;
    const BalanceFreezeStatus status = context.balance.FreezeBuy(
        command.order_id, command.symbol_id, freeze_price, command.qty,
        request.fee_terms, &frozen_amount);
    if (status != BalanceFreezeStatus::kOk) {
      return MakeFreezeReject(command, status);
    }

    trading::RiskDecision decision = MakePassDecision(command);
    decision.risk_price = freeze_price;
    decision.frozen_amount = frozen_amount;
    return decision;
  }

 private:
  static trading::RiskDecision MakeFreezeReject(
      const trading::OrderCommand& command,
      BalanceFreezeStatus status) {
    switch (status) {
      case BalanceFreezeStatus::kInsufficientFunds:
        return MakeRejectDecision(
            command, trading::RejectReason::kInsufficientFunds);
      case BalanceFreezeStatus::kInsufficientPosition:
        return MakeRejectDecision(
            command, trading::RejectReason::kInsufficientPosition);
      case BalanceFreezeStatus::kDuplicateOrder:
      case BalanceFreezeStatus::kInvalidOrder:
      case BalanceFreezeStatus::kOverflow:
        return MakeRejectDecision(
            command, trading::RejectReason::kInvalidOrder);
      case BalanceFreezeStatus::kOk:
        break;
    }
    return MakeRejectDecision(
        command, trading::RejectReason::kInvalidOrder);
  }
};

}  // namespace riskgate
