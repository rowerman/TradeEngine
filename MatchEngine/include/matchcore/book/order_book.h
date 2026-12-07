#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <functional>
#include <map>
#include <memory_resource>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <utility>

#include "matchcore/book/order_node.h"
#include "matchcore/book/pmr_pool.h"
#include "matchcore/book/price_level.h"
#include "trading_common/events.h"

namespace matchcore {

template <typename Sink>
concept MatchEventSink =
    requires(Sink& sink, const trading::MatchEvent& event) {
      { sink.OnMatchEvent(event) } -> std::same_as<void>;
    };

namespace detail {

[[nodiscard]] bool IsValidNewOrderCommand(
    const trading::OrderCommand& command, trading::SymbolId symbol_id) noexcept;

[[nodiscard]] bool IsValidCancelCommand(
    const trading::OrderCommand& command, trading::SymbolId symbol_id) noexcept;

[[nodiscard]] trading::OrderAckEvent MakeAckEvent(
    const trading::OrderCommand& command) noexcept;

[[nodiscard]] trading::OrderRejectedEvent MakeRejectedEvent(
    const trading::OrderCommand& command,
    trading::RejectReason reason) noexcept;

[[nodiscard]] trading::OrderCanceledEvent MakeCanceledEvent(
    const trading::OrderCommand& command, trading::OrderId order_id,
    trading::AccountId account_id, trading::Side side,
    trading::Qty canceled_qty) noexcept;

}  // namespace detail

// 单标的、单线程独占的限价订单簿。
template <std::size_t OrderCapacity>
  requires(OrderCapacity > 0)
class OrderBook {
 public:
  using value_type = trading::OrderCommand;
  using size_type = std::size_t;

  explicit OrderBook(trading::SymbolId symbol_id,
                     trading::TradeId first_trade_id = 1)
      : symbol_id_(symbol_id),
        next_trade_id_(first_trade_id),
        bids_(std::greater<trading::Price>{},
              LevelAllocator{&book_resource_}),
        asks_(std::less<trading::Price>{}, LevelAllocator{&book_resource_}),
        orders_(&book_resource_) {}

  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;
  OrderBook(OrderBook&&) = delete;
  OrderBook& operator=(OrderBook&&) = delete;

  // 处理一条新单或撤单命令，并通过 sink 按发生顺序发布事件。
  template <MatchEventSink Sink>
  bool Process(const trading::OrderCommand& command, Sink& sink) {
    if (command.symbol_id != symbol_id_) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }

    switch (command.cmd_type) {
      case trading::CmdType::kNewOrder:
        return SubmitNewOrder(command, sink);
      case trading::CmdType::kCancelOrder:
        return CancelOrder(command, sink);
    }
    return Reject(command, trading::RejectReason::kInvalidOrder, sink);
  }

  [[nodiscard]] trading::SymbolId symbol_id() const noexcept {
    return symbol_id_;
  }

  [[nodiscard]] std::optional<trading::Price> BestBid() const noexcept {
    if (bids_.empty()) {
      return std::nullopt;
    }
    return bids_.begin()->first;
  }

  [[nodiscard]] std::optional<trading::Price> BestAsk() const noexcept {
    if (asks_.empty()) {
      return std::nullopt;
    }
    return asks_.begin()->first;
  }

  [[nodiscard]] trading::Qty LevelQuantity(trading::Side side,
                                           trading::Price price) const noexcept {
    const PriceLevel* level = FindLevel(side, price);
    return level == nullptr ? 0 : level->total_qty;
  }

  [[nodiscard]] size_type ActiveOrderCount() const noexcept {
    return orders_.size();
  }

  [[nodiscard]] bool ContainsOrder(trading::OrderId order_id) const noexcept {
    return orders_.contains(order_id);
  }

 private:
  using LevelValue = std::pair<const trading::Price, PriceLevel>;
  using LevelAllocator = std::pmr::polymorphic_allocator<LevelValue>;
  using BidLevels =
      std::map<trading::Price, PriceLevel, std::greater<trading::Price>,
               LevelAllocator>;
  using AskLevels =
      std::map<trading::Price, PriceLevel, std::less<trading::Price>,
               LevelAllocator>;
  using OrderIndex =
      std::pmr::unordered_map<trading::OrderId, OrderNode*>;

  template <MatchEventSink Sink>
  bool SubmitNewOrder(const trading::OrderCommand& command, Sink& sink) {
    if (!detail::IsValidNewOrderCommand(command, symbol_id_) ||
        orders_.contains(command.order_id)) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }
    if (command.order_type == trading::OrderType::kFOK &&
        !CanFullyFill(command.side, command.price, command.qty)) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }

    OrderNode* pooled_node = nullptr;
    if (command.order_type == trading::OrderType::kLimit) {
      pooled_node = order_pool_.Acquire();
      if (pooled_node == nullptr) {
        return Reject(command, trading::RejectReason::kSystemUnavailable, sink);
      }
    }

    OrderNode local_node;
    OrderNode& taker = pooled_node != nullptr ? *pooled_node : local_node;
    InitializeTaker(taker, command, next_sequence_++);
    sink.OnMatchEvent(detail::MakeAckEvent(command));
    Match(taker, command, sink);

    const bool rests_on_book =
        taker.leaves_qty > 0 &&
        command.order_type == trading::OrderType::kLimit;
    if (rests_on_book) {
      AddRestingOrder(&taker, taker.price);
    } else if (taker.leaves_qty > 0) {
      sink.OnMatchEvent(detail::MakeCanceledEvent(
          command, taker.order_id, taker.account_id, taker.side,
          taker.leaves_qty));
    }

    if (pooled_node != nullptr && !rests_on_book) {
      order_pool_.Release(pooled_node);
    }
    return true;
  }

  template <MatchEventSink Sink>
  bool CancelOrder(const trading::OrderCommand& command, Sink& sink) {
    if (!detail::IsValidCancelCommand(command, symbol_id_)) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }

    const auto order_it = orders_.find(command.order_id);
    if (order_it == orders_.end() ||
        order_it->second->account_id != command.account_id) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }

    OrderNode* node = order_it->second;
    const trading::Side side = node->side;
    const trading::Price price = node->price;
    const trading::OrderId order_id = node->order_id;
    const trading::AccountId account_id = node->account_id;
    const trading::Qty canceled_qty = node->leaves_qty;
    const auto canceled_event = detail::MakeCanceledEvent(
        command, order_id, account_id, side, canceled_qty);

    PriceLevel* level = node->level;
    level->Remove(node);
    if (level->Empty()) {
      if (side == trading::Side::kBuy) {
        bids_.erase(price);
      } else {
        asks_.erase(price);
      }
    }

    orders_.erase(order_it);
    order_pool_.Release(node);
    sink.OnMatchEvent(canceled_event);
    return true;
  }

  void InitializeTaker(OrderNode& node,
                       const trading::OrderCommand& command,
                       trading::SeqNum seq_num) noexcept {
    node.order_id = command.order_id;
    node.account_id = command.account_id;
    node.price = command.price;
    node.leaves_qty = command.qty;
    node.seq_num = seq_num;
    node.side = command.side;
    node.prev = nullptr;
    node.next = nullptr;
    node.level = nullptr;
  }

  void AddRestingOrder(OrderNode* node, trading::Price price) {
    node->price = price;
    if (node->side == trading::Side::kBuy) {
      auto [level_it, inserted] = bids_.try_emplace(price);
      if (inserted) {
        level_it->second.price = price;
      }
      level_it->second.PushBack(node);
    } else {
      auto [level_it, inserted] = asks_.try_emplace(price);
      if (inserted) {
        level_it->second.price = price;
      }
      level_it->second.PushBack(node);
    }
    orders_.emplace(node->order_id, node);
  }

  template <MatchEventSink Sink>
  void Match(OrderNode& taker, const trading::OrderCommand& command,
             Sink& sink) {
    if (taker.side == trading::Side::kBuy) {
      MatchAgainst(asks_, taker, command, sink);
    } else {
      MatchAgainst(bids_, taker, command, sink);
    }
  }

  template <typename Levels, MatchEventSink Sink>
  void MatchAgainst(Levels& levels, OrderNode& taker,
                    const trading::OrderCommand& command, Sink& sink) {
    while (taker.leaves_qty > 0 && !levels.empty()) {
      auto level_it = levels.begin();
      PriceLevel& level = level_it->second;
      if (command.order_type != trading::OrderType::kMarket &&
          !IsMarketable(command.side, command.price, level.price)) {
        break;
      }

      OrderNode* maker = level.head;
      const trading::Qty fill_qty =
          std::min(taker.leaves_qty, maker->leaves_qty);
      taker.leaves_qty -= fill_qty;
      maker->leaves_qty -= fill_qty;
      level.total_qty -= fill_qty;

      const trading::TradeEvent trade{
          .trade_id = next_trade_id_++,
          .symbol_id = symbol_id_,
          .aggressor_side = taker.side,
          .exec_price = level.price,
          .exec_qty = fill_qty,
          .maker_order_id = maker->order_id,
          .maker_account_id = maker->account_id,
          .maker_leaves_qty = maker->leaves_qty,
          .taker_order_id = taker.order_id,
          .taker_account_id = taker.account_id,
          .taker_leaves_qty = taker.leaves_qty,
          .timestamp_ns = command.timestamp_ns,
      };

      if (maker->leaves_qty == 0) {
        level.Remove(maker);
        if (level.Empty()) {
          levels.erase(level_it);
        }
        orders_.erase(maker->order_id);
        order_pool_.Release(maker);
      }
      sink.OnMatchEvent(trade);
    }
  }

  [[nodiscard]] static bool IsMarketable(trading::Side aggressor_side,
                                         trading::Price limit_price,
                                         trading::Price maker_price) noexcept {
    return aggressor_side == trading::Side::kBuy ? limit_price >= maker_price
                                                 : limit_price <= maker_price;
  }

  [[nodiscard]] bool CanFullyFill(trading::Side side,
                                  trading::Price limit_price,
                                  trading::Qty qty) const noexcept {
    trading::Qty available = 0;
    if (side == trading::Side::kBuy) {
      for (const auto& [price, level] : asks_) {
        if (!IsMarketable(side, limit_price, price)) {
          break;
        }
        available += level.total_qty;
        if (available >= qty) {
          return true;
        }
      }
    } else {
      for (const auto& [price, level] : bids_) {
        if (!IsMarketable(side, limit_price, price)) {
          break;
        }
        available += level.total_qty;
        if (available >= qty) {
          return true;
        }
      }
    }
    return false;
  }

  [[nodiscard]] const PriceLevel* FindLevel(trading::Side side,
                                            trading::Price price) const noexcept {
    if (side == trading::Side::kBuy) {
      const auto level_it = bids_.find(price);
      return level_it == bids_.end() ? nullptr : &level_it->second;
    }
    const auto level_it = asks_.find(price);
    return level_it == asks_.end() ? nullptr : &level_it->second;
  }

  template <MatchEventSink Sink>
  bool Reject(const trading::OrderCommand& command,
              trading::RejectReason reason, Sink& sink) {
    sink.OnMatchEvent(detail::MakeRejectedEvent(command, reason));
    return false;
  }

  trading::SymbolId symbol_id_;
  trading::TradeId next_trade_id_;
  trading::SeqNum next_sequence_{1};
  OrderPool<OrderNode, OrderCapacity> order_pool_;
  std::pmr::unsynchronized_pool_resource book_resource_;
  BidLevels bids_;
  AskLevels asks_;
  OrderIndex orders_;
};

}  // namespace matchcore
