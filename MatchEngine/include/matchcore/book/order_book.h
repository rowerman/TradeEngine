#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <functional>
#include <limits>
#include <map>
#include <memory_resource>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "matchcore/book/order_node.h"
#include "matchcore/book/pmr_pool.h"
#include "matchcore/book/price_level.h"
#include "trading_common/events.h"

namespace matchcore {

template <typename Sink>
concept MatchOutputSink =
    requires(Sink& sink, const trading::MatchEvent& event,
             const trading::L2LevelDelta& delta) {
      { sink.OnMatchEvent(event) } -> std::same_as<void>;
      { sink.OnL2Delta(delta) } -> std::same_as<void>;
    };

template <typename Allocator>
concept OrderNodeAllocatorPolicy =
    std::default_initializable<Allocator> &&
    requires(Allocator& allocator) {
      { allocator.Acquire() } -> std::same_as<OrderNode*>;
      {
        allocator.Release(std::declval<OrderNode*>())
      } noexcept -> std::same_as<void>;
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

// 单标的、单线程独占的限价订单簿，订单节点分配策略可注入。
template <
    std::size_t OrderCapacity,
    typename NodeAllocator = OrderPool<OrderNode, OrderCapacity>>
  requires(OrderCapacity > 0 &&
           OrderNodeAllocatorPolicy<NodeAllocator>)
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
  template <MatchOutputSink Sink>
  bool Process(const trading::OrderCommand& command, Sink& sink) {
    return ProcessCommand(command, std::nullopt, sink);
  }

  // 使用 Sequencer 分配的全局序号处理命令。
  template <MatchOutputSink Sink>
  bool Process(const trading::OrderCommand& command,
               trading::SeqNum seq_num, Sink& sink) {
    return ProcessCommand(command, seq_num, sink);
  }

  // 返回活动订单的全局定序号，订单不存在时返回空。
  [[nodiscard]] std::optional<trading::SeqNum> OrderSequence(
      trading::OrderId order_id) const noexcept {
    const auto order_it = orders_.find(order_id);
    return order_it == orders_.end()
               ? std::nullopt
               : std::optional<trading::SeqNum>(order_it->second->seq_num);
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

  // 按全局定序号访问全部活跃订单，可恢复同价位 FIFO 顺序。
  template <typename Visitor>
  void ForEachActiveOrderBySequence(Visitor&& visitor) const {
    std::vector<const OrderNode*> active_orders;
    active_orders.reserve(orders_.size());
    for (const auto& [order_id, node] : orders_) {
      static_cast<void>(order_id);
      active_orders.push_back(node);
    }
    std::sort(active_orders.begin(), active_orders.end(),
              [](const OrderNode* lhs, const OrderNode* rhs) {
                return lhs->seq_num < rhs->seq_num;
              });
    for (const OrderNode* node : active_orders) {
      visitor(*node);
    }
  }

  // 按最佳价格优先导出 Top-N；不传 max_levels 时导出全部档位。
  [[nodiscard]] std::vector<trading::L2LevelDelta> ExportL2Snapshot(
      trading::Side side,
      std::optional<size_type> max_levels = std::nullopt) const {
    if (side == trading::Side::kBuy) {
      return BuildL2Snapshot(bids_, side, max_levels);
    }
    if (side == trading::Side::kSell) {
      return BuildL2Snapshot(asks_, side, max_levels);
    }
    return {};
  }

 private:
  template <MatchOutputSink Sink>
  bool ProcessCommand(const trading::OrderCommand& command,
                      std::optional<trading::SeqNum> seq_num, Sink& sink) {
    if (command.symbol_id != symbol_id_) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }

    switch (command.cmd_type) {
      case trading::CmdType::kNewOrder:
        return SubmitNewOrder(command, seq_num, sink);
      case trading::CmdType::kCancelOrder:
        return CancelOrder(command, sink);
    }
    return Reject(command, trading::RejectReason::kInvalidOrder, sink);
  }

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

  template <MatchOutputSink Sink>
  bool SubmitNewOrder(const trading::OrderCommand& command,
                      std::optional<trading::SeqNum> seq_num, Sink& sink) {
    if (!detail::IsValidNewOrderCommand(command, symbol_id_) ||
        orders_.contains(command.order_id)) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }
    if (command.order_type == trading::OrderType::kFOK &&
        !CanFullyFill(command.side, command.price, command.qty)) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }

    OrderNode* allocated_node = nullptr;
    if (command.order_type == trading::OrderType::kLimit) {
      allocated_node = node_allocator_.Acquire();
      if (allocated_node == nullptr) {
        return Reject(command, trading::RejectReason::kSystemUnavailable, sink);
      }
    }

    OrderNode local_node;
    OrderNode& taker = allocated_node != nullptr ? *allocated_node : local_node;
    const trading::SeqNum order_seq_num =
        seq_num.has_value() ? *seq_num : next_sequence_++;
    InitializeTaker(taker, command, order_seq_num);
    sink.OnMatchEvent(detail::MakeAckEvent(command));
    Match(taker, command, sink);

    const bool rests_on_book =
        taker.leaves_qty > 0 &&
        command.order_type == trading::OrderType::kLimit;
    if (rests_on_book) {
      AddRestingOrder(&taker, taker.price, sink);
    } else if (taker.leaves_qty > 0) {
      sink.OnMatchEvent(detail::MakeCanceledEvent(
          command, taker.order_id, taker.account_id, taker.side,
          taker.leaves_qty));
    }

    if (allocated_node != nullptr && !rests_on_book) {
      node_allocator_.Release(allocated_node);
    }
    return true;
  }

  template <MatchOutputSink Sink>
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
    EmitLevelDelta(side, *level, sink);
    if (level->Empty()) {
      if (side == trading::Side::kBuy) {
        bids_.erase(price);
      } else {
        asks_.erase(price);
      }
    }

    orders_.erase(order_it);
    node_allocator_.Release(node);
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

  template <MatchOutputSink Sink>
  void AddRestingOrder(OrderNode* node, trading::Price price, Sink& sink) {
    node->price = price;
    PriceLevel* level = nullptr;
    if (node->side == trading::Side::kBuy) {
      auto [level_it, inserted] = bids_.try_emplace(price);
      if (inserted) {
        level_it->second.price = price;
      }
      level_it->second.PushBack(node);
      level = &level_it->second;
    } else {
      auto [level_it, inserted] = asks_.try_emplace(price);
      if (inserted) {
        level_it->second.price = price;
      }
      level_it->second.PushBack(node);
      level = &level_it->second;
    }
    orders_.emplace(node->order_id, node);
    EmitLevelDelta(node->side, *level, sink);
  }

  template <MatchOutputSink Sink>
  void Match(OrderNode& taker, const trading::OrderCommand& command,
             Sink& sink) {
    if (taker.side == trading::Side::kBuy) {
      MatchAgainst(asks_, taker, command, sink);
    } else {
      MatchAgainst(bids_, taker, command, sink);
    }
  }

  template <typename Levels, MatchOutputSink Sink>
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
        const trading::Side maker_side = maker->side;
        level.Remove(maker);
        EmitLevelDelta(maker_side, level, sink);
        if (level.Empty()) {
          levels.erase(level_it);
        }
        orders_.erase(maker->order_id);
        node_allocator_.Release(maker);
      } else {
        EmitLevelDelta(maker->side, level, sink);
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

  template <typename Levels>
  [[nodiscard]] std::vector<trading::L2LevelDelta> BuildL2Snapshot(
      const Levels& levels, trading::Side side,
      std::optional<size_type> max_levels) const {
    const size_type limit =
        max_levels.value_or(std::numeric_limits<size_type>::max());
    std::vector<trading::L2LevelDelta> snapshot;
    snapshot.reserve(std::min(levels.size(), limit));
    for (const auto& [price, level] : levels) {
      if (snapshot.size() == limit) {
        break;
      }
      snapshot.push_back({
          .symbol_id = symbol_id_,
          .side = side,
          .price = price,
          .new_total_qty = level.total_qty,
          .new_order_count = level.order_count,
      });
    }
    return snapshot;
  }

  template <MatchOutputSink Sink>
  void EmitLevelDelta(trading::Side side, const PriceLevel& level,
                      Sink& sink) const {
    sink.OnL2Delta({
        .symbol_id = symbol_id_,
        .side = side,
        .price = level.price,
        .new_total_qty = level.total_qty,
        .new_order_count = level.order_count,
    });
  }

  template <MatchOutputSink Sink>
  bool Reject(const trading::OrderCommand& command,
              trading::RejectReason reason, Sink& sink) {
    sink.OnMatchEvent(detail::MakeRejectedEvent(command, reason));
    return false;
  }

  trading::SymbolId symbol_id_;
  trading::TradeId next_trade_id_;
  trading::SeqNum next_sequence_{1};
  NodeAllocator node_allocator_;
  std::pmr::unsynchronized_pool_resource book_resource_;
  BidLevels bids_;
  AskLevels asks_;
  OrderIndex orders_;
};

}  // namespace matchcore
