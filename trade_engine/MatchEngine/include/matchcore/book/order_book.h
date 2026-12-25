#pragma once

#include <algorithm>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <functional>
#include <limits>
#include <map>
#include <memory_resource>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "matchcore/book/flat_order_index.h"
#include "matchcore/book/order_node.h"
#include "matchcore/book/pmr_pool.h"
#include "matchcore/book/price_level.h"
#include "matchcore/book/price_level_table.h"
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

enum class PriceLevelLayout {
  kFlatOrdered,
  kSparseOrdered,
};

namespace detail {

template <std::size_t Capacity, PriceLevelLayout Layout>
class PriceLevelStorage;

template <typename Compare>
class SparsePriceLevelTable {
 public:
  using LevelValue = std::pair<const trading::Price, PriceLevel>;
  using LevelAllocator = std::pmr::polymorphic_allocator<LevelValue>;
  using Table =
      std::map<trading::Price, PriceLevel, Compare, LevelAllocator>;

  explicit SparsePriceLevelTable(std::pmr::memory_resource* resource)
      : levels_(Compare{}, LevelAllocator{resource}) {}

  [[nodiscard]] bool empty() const noexcept { return levels_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return levels_.size(); }

  [[nodiscard]] PriceLevel* Find(trading::Price price) noexcept {
    const auto iterator = levels_.find(price);
    return iterator == levels_.end() ? nullptr : &iterator->second;
  }

  [[nodiscard]] const PriceLevel* Find(
      trading::Price price) const noexcept {
    const auto iterator = levels_.find(price);
    return iterator == levels_.end() ? nullptr : &iterator->second;
  }

  [[nodiscard]] PriceLevel* TryInsert(trading::Price price) noexcept {
    auto [iterator, inserted] = levels_.try_emplace(price);
    if (inserted) {
      iterator->second.price = price;
    }
    return &iterator->second;
  }

  bool Erase(trading::Price price) noexcept {
    return levels_.erase(price) != 0;
  }

  // 清空全部档位并向底层 memory_resource 归还节点内存。
  void Clear() noexcept { levels_.clear(); }

  [[nodiscard]] PriceLevel& Best() noexcept {
    return levels_.begin()->second;
  }

  [[nodiscard]] const PriceLevel& Best() const noexcept {
    return levels_.begin()->second;
  }

  template <typename Visitor>
  void ForEachUntil(Visitor&& visitor) const {
    for (const auto& [price, level] : levels_) {
      if (!visitor(price, level)) {
        return;
      }
    }
  }

 private:
  Table levels_;
};

template <std::size_t Capacity>
class PriceLevelStorage<Capacity, PriceLevelLayout::kFlatOrdered> {
 public:
  using BidLevels =
      PriceLevelTable<Capacity, std::greater<trading::Price>>;
  using AskLevels =
      PriceLevelTable<Capacity, std::less<trading::Price>>;

  explicit PriceLevelStorage(std::pmr::memory_resource*) noexcept {}

  [[nodiscard]] BidLevels& bids() noexcept { return bids_; }
  [[nodiscard]] const BidLevels& bids() const noexcept { return bids_; }
  [[nodiscard]] AskLevels& asks() noexcept { return asks_; }
  [[nodiscard]] const AskLevels& asks() const noexcept { return asks_; }

 private:
  BidLevels bids_;
  AskLevels asks_;
};

template <std::size_t Capacity>
class PriceLevelStorage<Capacity, PriceLevelLayout::kSparseOrdered> {
 public:
  using BidLevels =
      SparsePriceLevelTable<std::greater<trading::Price>>;
  using AskLevels =
      SparsePriceLevelTable<std::less<trading::Price>>;

  explicit PriceLevelStorage(std::pmr::memory_resource* resource)
      : bids_(resource), asks_(resource) {}

  [[nodiscard]] BidLevels& bids() noexcept { return bids_; }
  [[nodiscard]] const BidLevels& bids() const noexcept { return bids_; }
  [[nodiscard]] AskLevels& asks() noexcept { return asks_; }
  [[nodiscard]] const AskLevels& asks() const noexcept { return asks_; }

 private:
  BidLevels bids_;
  AskLevels asks_;
};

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
    typename NodeAllocator = OrderPool<OrderNode, OrderCapacity>,
    PriceLevelLayout LevelLayout = PriceLevelLayout::kFlatOrdered>
  requires(OrderCapacity > 0 &&
           OrderNodeAllocatorPolicy<NodeAllocator>)
class OrderBook {
 public:
  using value_type = trading::OrderCommand;
  using size_type = std::size_t;

  // 构造订单簿；resource 为空时使用内部内存池。
  explicit OrderBook(trading::SymbolId symbol_id,
                     trading::TradeId first_trade_id = 1,
                     std::pmr::memory_resource* resource = nullptr)
      : symbol_id_(symbol_id),
        next_trade_id_(first_trade_id),
        levels_(resource != nullptr ? resource : &book_resource_) {}

  ~OrderBook() noexcept { ReleaseAll(); }

  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;
  OrderBook(OrderBook&&) = delete;
  OrderBook& operator=(OrderBook&&) = delete;

  // 释放全部活跃挂单节点并清空盘口与索引；幂等且不抛出异常。
  void ReleaseAll() noexcept {
    ReleaseNodesIn(levels_.bids());
    ReleaseNodesIn(levels_.asks());
    levels_.bids().Clear();
    levels_.asks().Clear();
    orders_.Clear();
  }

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

  // 集合竞价阶段只接收限价新单并挂入盘口，不触发连续撮合。
  template <MatchOutputSink Sink>
  bool StageCallAuctionOrder(const trading::OrderCommand& command,
                             trading::SeqNum seq_num, Sink& sink) {
    if (!detail::IsValidNewOrderCommand(command, symbol_id_) ||
        command.order_type != trading::OrderType::kLimit ||
        orders_.contains(command.order_id)) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }

    OrderNode* node = node_allocator_.Acquire();
    if (node == nullptr) {
      return Reject(command, trading::RejectReason::kSystemUnavailable, sink);
    }
    InitializeTaker(*node, command, seq_num);
    sink.OnMatchEvent(detail::MakeAckEvent(command));
    AddRestingOrder(node, node->price, sink);
    return true;
  }

  // 以给定平衡价批量撮合交叉订单；未成交部分保留原节点进入连续竞价。
  template <MatchOutputSink Sink>
  trading::Qty CrossCallAuction(trading::Price clearing_price,
                                std::uint64_t timestamp_ns, Sink& sink) {
    if (clearing_price <= 0) {
      return 0;
    }

    std::vector<OrderNode*> buyers;
    std::vector<OrderNode*> sellers;
    buyers.reserve(orders_.size());
    sellers.reserve(orders_.size());
    CollectCallAuctionOrders(levels_.bids(), trading::Side::kBuy,
                             clearing_price, buyers);
    CollectCallAuctionOrders(levels_.asks(), trading::Side::kSell,
                             clearing_price, sellers);

    trading::Qty executed_qty = 0;
    size_type buyer_index = 0;
    size_type seller_index = 0;
    while (buyer_index < buyers.size() &&
           seller_index < sellers.size()) {
      OrderNode* buyer = buyers[buyer_index];
      OrderNode* seller = sellers[seller_index];
      const trading::Qty fill_qty =
          std::min(buyer->leaves_qty, seller->leaves_qty);

      orders_.PreserveBeforeMutation(buyer);
      orders_.PreserveBeforeMutation(seller);
      buyer->leaves_qty -= fill_qty;
      seller->leaves_qty -= fill_qty;

      PriceLevel* bid_level = buyer->level;
      PriceLevel* ask_level = seller->level;
      bid_level->total_qty -= fill_qty;
      ask_level->total_qty -= fill_qty;

      const bool buyer_filled = buyer->leaves_qty == 0;
      const bool seller_filled = seller->leaves_qty == 0;
      const bool buyer_is_maker =
          buyer->seq_num <= seller->seq_num;
      const trading::OrderId buyer_order_id = buyer->order_id;
      const trading::OrderId seller_order_id = seller->order_id;
      const trading::AccountId buyer_account_id = buyer->account_id;
      const trading::AccountId seller_account_id = seller->account_id;
      const trading::Qty buyer_leaves_qty = buyer->leaves_qty;
      const trading::Qty seller_leaves_qty = seller->leaves_qty;

      const trading::TradeEvent trade{
          .trade_id = next_trade_id_++,
          .symbol_id = symbol_id_,
          .aggressor_side = buyer_is_maker ? trading::Side::kSell
                                           : trading::Side::kBuy,
          .exec_price = clearing_price,
          .exec_qty = fill_qty,
          .maker_order_id =
              buyer_is_maker ? buyer_order_id : seller_order_id,
          .maker_account_id =
              buyer_is_maker ? buyer_account_id : seller_account_id,
          .maker_leaves_qty =
              buyer_is_maker ? buyer_leaves_qty : seller_leaves_qty,
          .taker_order_id =
              buyer_is_maker ? seller_order_id : buyer_order_id,
          .taker_account_id =
              buyer_is_maker ? seller_account_id : buyer_account_id,
          .taker_leaves_qty =
              buyer_is_maker ? seller_leaves_qty : buyer_leaves_qty,
          .timestamp_ns = timestamp_ns,
      };

      if (buyer_filled) {
        bid_level->Remove(buyer);
      }
      if (seller_filled) {
        ask_level->Remove(seller);
      }

      const trading::L2LevelDelta bid_delta = MakeLevelDelta(
          trading::Side::kBuy, *bid_level);
      const trading::L2LevelDelta ask_delta = MakeLevelDelta(
          trading::Side::kSell, *ask_level);
      if (bid_level->Empty()) {
        static_cast<void>(levels_.bids().Erase(bid_level->price));
      }
      if (ask_level->Empty()) {
        static_cast<void>(levels_.asks().Erase(ask_level->price));
      }

      if (buyer_filled) {
        static_cast<void>(orders_.erase(buyer_order_id));
        node_allocator_.Release(buyer);
        ++buyer_index;
      }
      if (seller_filled) {
        static_cast<void>(orders_.erase(seller_order_id));
        node_allocator_.Release(seller);
        ++seller_index;
      }

      sink.OnL2Delta(bid_delta);
      sink.OnL2Delta(ask_delta);
      sink.OnMatchEvent(trade);
      executed_qty += fill_qty;
    }
    return executed_qty;
  }

  // 返回活动订单的全局定序号，订单不存在时返回空。
  [[nodiscard]] std::optional<trading::SeqNum> OrderSequence(
      trading::OrderId order_id) const noexcept {
    const OrderNode* node = orders_.find(order_id);
    return node == nullptr
               ? std::nullopt
               : std::optional<trading::SeqNum>(node->seq_num);
  }

  [[nodiscard]] trading::SymbolId symbol_id() const noexcept {
    return symbol_id_;
  }

  [[nodiscard]] std::optional<trading::Price> BestBid() const noexcept {
    if (levels_.bids().empty()) {
      return std::nullopt;
    }
    return levels_.bids().Best().price;
  }

  [[nodiscard]] std::optional<trading::Price> BestAsk() const noexcept {
    if (levels_.asks().empty()) {
      return std::nullopt;
    }
    return levels_.asks().Best().price;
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
    orders_.ForEachActive(
        [&active_orders](const OrderNode& node) {
          active_orders.push_back(&node);
        });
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
      return BuildL2Snapshot(levels_.bids(), side, max_levels);
    }
    if (side == trading::Side::kSell) {
      return BuildL2Snapshot(levels_.asks(), side, max_levels);
    }
    return {};
  }

  // 建立当前订单集合的位点快照；快照期间的后续命令不会改变该位点。
  void BeginOrderSnapshot() {
    orders_.BeginSnapshot();
  }

  // 最多导出 max_orders 条位点订单；返回 true 表示快照已经完成。
  bool AdvanceOrderSnapshot(
      size_type max_orders,
      std::vector<OrderSnapshot>& output) {
    return orders_.AdvanceSnapshot(max_orders, output);
  }

  [[nodiscard]] bool HasActiveOrderSnapshot() const noexcept {
    return orders_.snapshot_active();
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

  using Levels =
      detail::PriceLevelStorage<OrderCapacity, LevelLayout>;
  using OrderIndex = FlatOrderIndex<OrderCapacity>;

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

    OrderNode* node = orders_.find(command.order_id);
    if (node == nullptr || node->account_id != command.account_id) {
      return Reject(command, trading::RejectReason::kInvalidOrder, sink);
    }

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
        static_cast<void>(levels_.bids().Erase(price));
      } else {
        static_cast<void>(levels_.asks().Erase(price));
      }
    }

    static_cast<void>(orders_.erase(order_id));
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
      level = levels_.bids().TryInsert(price);
    } else {
      level = levels_.asks().TryInsert(price);
    }
    assert(level != nullptr);
    level->PushBack(node);
    const bool inserted = orders_.emplace(node->order_id, node);
    assert(inserted);
    static_cast<void>(inserted);
    EmitLevelDelta(node->side, *level, sink);
  }

  template <MatchOutputSink Sink>
  void Match(OrderNode& taker, const trading::OrderCommand& command,
             Sink& sink) {
    if (taker.side == trading::Side::kBuy) {
      MatchAgainst(levels_.asks(), taker, command, sink);
    } else {
      MatchAgainst(levels_.bids(), taker, command, sink);
    }
  }

  template <typename Levels, MatchOutputSink Sink>
  void MatchAgainst(Levels& levels, OrderNode& taker,
                    const trading::OrderCommand& command, Sink& sink) {
    while (taker.leaves_qty > 0 && !levels.empty()) {
      PriceLevel& level = levels.Best();
      if (command.order_type != trading::OrderType::kMarket &&
          !IsMarketable(command.side, command.price, level.price)) {
        break;
      }

      OrderNode* maker = level.head;
      const trading::Qty fill_qty =
          std::min(taker.leaves_qty, maker->leaves_qty);
      orders_.PreserveBeforeMutation(maker);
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
        const trading::Price level_price = level.price;
        const trading::OrderId maker_order_id = maker->order_id;
        level.Remove(maker);
        EmitLevelDelta(maker_side, level, sink);
        if (level.Empty()) {
          static_cast<void>(levels.Erase(level_price));
        }
        static_cast<void>(orders_.erase(maker_order_id));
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
      levels_.asks().ForEachUntil([&](trading::Price price,
                                      const PriceLevel& level) {
        if (!IsMarketable(side, limit_price, price)) {
          return false;
        }
        available += level.total_qty;
        return available < qty;
      });
      return available >= qty;
    }
    levels_.bids().ForEachUntil([&](trading::Price price,
                                    const PriceLevel& level) {
      if (!IsMarketable(side, limit_price, price)) {
        return false;
      }
      available += level.total_qty;
      return available < qty;
    });
    return available >= qty;
  }

  template <typename Levels>
  void CollectCallAuctionOrders(
      const Levels& levels, trading::Side side,
      trading::Price clearing_price,
      std::vector<OrderNode*>& output) const {
    levels.ForEachUntil([&](trading::Price price,
                            const PriceLevel& level) {
      const bool eligible =
          side == trading::Side::kBuy ? price >= clearing_price
                                      : price <= clearing_price;
      if (!eligible) {
        return false;
      }
      for (OrderNode* node = level.head; node != nullptr;
           node = node->next) {
        output.push_back(node);
      }
      return true;
    });
  }

  [[nodiscard]] const PriceLevel* FindLevel(trading::Side side,
                                            trading::Price price) const noexcept {
    if (side == trading::Side::kBuy) {
      return levels_.bids().Find(price);
    }
    return levels_.asks().Find(price);
  }

  template <typename Levels>
  [[nodiscard]] std::vector<trading::L2LevelDelta> BuildL2Snapshot(
      const Levels& levels, trading::Side side,
      std::optional<size_type> max_levels) const {
    const size_type limit =
        max_levels.value_or(std::numeric_limits<size_type>::max());
    std::vector<trading::L2LevelDelta> snapshot;
    snapshot.reserve(std::min(levels.size(), limit));
    levels.ForEachUntil([&](trading::Price price,
                            const PriceLevel& level) {
      if (snapshot.size() == limit) {
        return false;
      }
      snapshot.push_back({
          .symbol_id = symbol_id_,
          .side = side,
          .price = price,
          .new_total_qty = level.total_qty,
          .new_order_count = level.order_count,
      });
      return snapshot.size() < limit;
    });
    return snapshot;
  }

  template <MatchOutputSink Sink>
  void EmitLevelDelta(trading::Side side, const PriceLevel& level,
                      Sink& sink) const {
    sink.OnL2Delta(MakeLevelDelta(side, level));
  }

  [[nodiscard]] trading::L2LevelDelta MakeLevelDelta(
      trading::Side side, const PriceLevel& level) const noexcept {
    return {
        .symbol_id = symbol_id_,
        .side = side,
        .price = level.price,
        .new_total_qty = level.total_qty,
        .new_order_count = level.order_count,
    };
  }

  template <typename Levels>
  void ReleaseNodesIn(Levels& levels) noexcept {
    levels.ForEachUntil([this](trading::Price,
                               const PriceLevel& level) noexcept {
      OrderNode* node = level.head;
      while (node != nullptr) {
        // 先保存 next 指针，避免 Release 回收节点后悬空读取。
        OrderNode* next = node->next;
        node_allocator_.Release(node);
        node = next;
      }
      return true;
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
  Levels levels_;
  OrderIndex orders_;
};

}  // namespace matchcore
