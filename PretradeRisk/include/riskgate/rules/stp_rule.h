#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>

#include "riskgate/rules/concepts.h"
#include "trading_common/events.h"

namespace riskgate {

// 单个账户在全部标的上的活跃订单和买卖价位。
class SelfTradePreventionState {
 public:
  bool AddOrder(const trading::OrderCommand& command) {
    if (command.cmd_type != trading::CmdType::kNewOrder ||
        command.order_type != trading::OrderType::kLimit ||
        command.price <= 0 || command.qty <= 0 ||
        orders_.contains(command.order_id)) {
      return false;
    }

    orders_.emplace(
        command.order_id,
        ActiveOrder{
            .symbol_id = command.symbol_id,
            .side = command.side,
            .price = command.price,
            .leaves_qty = command.qty,
        });
    SymbolBook& book = books_[command.symbol_id];
    if (command.side == trading::Side::kBuy) {
      book.buys[command.price][command.order_id] = command.qty;
    } else {
      book.sells[command.price][command.order_id] = command.qty;
    }
    return true;
  }

  bool UpdateLeaves(trading::OrderId order_id, trading::Qty leaves_qty) {
    if (leaves_qty < 0) {
      return false;
    }
    if (leaves_qty == 0) {
      return RemoveOrder(order_id);
    }

    const auto order = orders_.find(order_id);
    if (order == orders_.end()) {
      return false;
    }
    ActiveOrder& active = order->second;
    auto book = books_.find(active.symbol_id);
    if (book == books_.end()) {
      return false;
    }

    auto level = FindLevel(book->second, active.side, active.price);
    if (level == nullptr) {
      return false;
    }
    const auto entry = level->find(order_id);
    if (entry == level->end()) {
      return false;
    }
    entry->second = leaves_qty;
    active.leaves_qty = leaves_qty;
    return true;
  }

  bool RemoveOrder(trading::OrderId order_id) {
    const auto order = orders_.find(order_id);
    if (order == orders_.end()) {
      return false;
    }

    const ActiveOrder active = order->second;
    auto book = books_.find(active.symbol_id);
    if (book == books_.end()) {
      return false;
    }
    auto level = FindLevel(book->second, active.side, active.price);
    if (level == nullptr) {
      return false;
    }
    level->erase(order_id);
    if (level->empty()) {
      if (active.side == trading::Side::kBuy) {
        book->second.buys.erase(active.price);
      } else {
        book->second.sells.erase(active.price);
      }
    }
    if (book->second.buys.empty() && book->second.sells.empty()) {
      books_.erase(book);
    }
    orders_.erase(order);
    return true;
  }

  bool WouldCross(const trading::OrderCommand& command) const {
    const auto book = books_.find(command.symbol_id);
    if (book == books_.end()) {
      return false;
    }

    if (command.side == trading::Side::kBuy) {
      if (command.order_type == trading::OrderType::kMarket) {
        return !book->second.sells.empty();
      }
      return !book->second.sells.empty() &&
             command.price >= book->second.sells.begin()->first;
    }
    if (command.order_type == trading::OrderType::kMarket) {
      return !book->second.buys.empty();
    }
    return !book->second.buys.empty() &&
           command.price <= book->second.buys.begin()->first;
  }

  std::optional<trading::Price> HighestBuyPrice(
      trading::SymbolId symbol_id) const {
    const auto book = books_.find(symbol_id);
    if (book == books_.end() || book->second.buys.empty()) {
      return std::nullopt;
    }
    return book->second.buys.begin()->first;
  }

  std::optional<trading::Price> LowestSellPrice(
      trading::SymbolId symbol_id) const {
    const auto book = books_.find(symbol_id);
    if (book == books_.end() || book->second.sells.empty()) {
      return std::nullopt;
    }
    return book->second.sells.begin()->first;
  }

  std::size_t ActiveOrderCount() const noexcept { return orders_.size(); }

 private:
  struct ActiveOrder {
    trading::SymbolId symbol_id{0};
    trading::Side side{trading::Side::kBuy};
    trading::Price price{0};
    trading::Qty leaves_qty{0};
  };

  using BuyLevels = std::map<
      trading::Price,
      std::map<trading::OrderId, trading::Qty>,
      std::greater<trading::Price>>;
  using SellLevels =
      std::map<trading::Price,
               std::map<trading::OrderId, trading::Qty>>;

  struct SymbolBook {
    BuyLevels buys;
    SellLevels sells;
  };

  static std::map<trading::OrderId, trading::Qty>* FindLevel(
      SymbolBook& book, trading::Side side, trading::Price price) {
    if (side == trading::Side::kBuy) {
      const auto level = book.buys.find(price);
      return level == book.buys.end() ? nullptr : &level->second;
    }
    const auto level = book.sells.find(price);
    return level == book.sells.end() ? nullptr : &level->second;
  }

  std::unordered_map<trading::SymbolId, SymbolBook> books_;
  std::unordered_map<trading::OrderId, ActiveOrder> orders_;
};

template <typename Context>
concept SelfTradePreventionContext = requires(
    Context& context, const trading::OrderCommand& command) {
  {
    context.self_trade_prevention.WouldCross(command)
  } -> std::same_as<bool>;
};

// 拒绝与账户现有活跃订单交叉的新单。
class SelfTradePreventionRule {
 public:
  template <SelfTradePreventionContext Context>
  trading::RiskDecision Check(
      const trading::RiskOrderRequest& request,
      Context& context,
      const RiskConfig& config) const {
    const trading::OrderCommand& command = request.command;
    static_cast<void>(config);
    if (command.cmd_type == trading::CmdType::kCancelOrder) {
      return MakePassDecision(command);
    }
    if (context.self_trade_prevention.WouldCross(command)) {
      return MakeRejectDecision(command, trading::RejectReason::kSelfTrade);
    }
    return MakePassDecision(command);
  }
};

}  // namespace riskgate
