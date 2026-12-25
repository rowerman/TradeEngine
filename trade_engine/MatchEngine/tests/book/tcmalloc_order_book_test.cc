#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/book/order_book.h"
#include "matchcore/book/tcmalloc_node_allocator.h"
#include "te/mem/pmr_resource.h"
#include "te/mem/tcmalloc_lite.h"

namespace {

constexpr bool IsSanitizerBuild() noexcept {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
  return true;
#else
  return false;
#endif
#else
  return false;
#endif
}

constexpr std::size_t kInvariantOrderCount =
    IsSanitizerBuild() ? 100'000U
                       : (
#if defined(NDEBUG)
                             1'000'000U
#else
                             200'000U
#endif
                         );

struct SimpleCollector {
  std::vector<trading::MatchEvent> events;
  std::vector<trading::L2LevelDelta> deltas;

  void OnMatchEvent(const trading::MatchEvent& event) {
    events.push_back(event);
  }

  void OnL2Delta(const trading::L2LevelDelta& delta) {
    deltas.push_back(delta);
  }
};

trading::OrderCommand MakeNewOrder(
    trading::OrderId order_id, trading::Side side, trading::OrderType order_type,
    trading::Price price, trading::Qty qty,
    trading::AccountId account_id = 1000) {
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = order_type,
      .symbol_id = 1,
      .order_id = order_id,
      .account_id = account_id,
      .price = price,
      .qty = qty,
      .timestamp_ns = order_id,
  };
}

trading::OrderCommand MakeCancelOrder(trading::OrderId order_id,
                                      trading::AccountId account_id = 1000) {
  return {
      .req_id = order_id + 10'000'000,
      .cmd_type = trading::CmdType::kCancelOrder,
      .symbol_id = 1,
      .order_id = order_id,
      .account_id = account_id,
      .timestamp_ns = order_id + 10'000'000,
  };
}

struct RefOrder {
  trading::Side side{trading::Side::kBuy};
  trading::Price price{0};
  trading::Qty leaves_qty{0};
};

struct RefLevel {
  trading::Qty total_qty{0};
  std::uint32_t order_count{0};
};

class InvariantTracker {
 public:
  void BeginCommand(const trading::OrderCommand& cmd) {
    current_cmd_ = cmd;
    current_taker_.reset();
    current_acked_ = false;
  }

  void OnMatchEvent(const trading::MatchEvent& event) {
    if (const auto* ack = std::get_if<trading::OrderAckEvent>(&event)) {
      ASSERT_EQ(ack->order_id, current_cmd_.order_id);
      ASSERT_EQ(current_cmd_.cmd_type, trading::CmdType::kNewOrder);
      current_acked_ = true;
      current_taker_ = RefOrder{
          .side = ack->side,
          .price = ack->price,
          .leaves_qty = ack->qty,
      };
      ++acked_orders_;
      if (ack->side == trading::Side::kBuy) {
        buy_acked_qty_ += static_cast<std::uint64_t>(ack->qty);
      } else {
        sell_acked_qty_ += static_cast<std::uint64_t>(ack->qty);
      }
      return;
    }

    if (const auto* trade = std::get_if<trading::TradeEvent>(&event)) {
      ASSERT_GT(trade->exec_qty, 0);
      ASSERT_GT(trade->exec_price, 0);
      ASSERT_NE(trade->maker_order_id, trade->taker_order_id);
      ASSERT_TRUE(current_taker_.has_value());
      ASSERT_EQ(trade->taker_order_id, current_cmd_.order_id);

      const auto maker_it = active_orders_.find(trade->maker_order_id);
      ASSERT_NE(maker_it, active_orders_.end());
      RefOrder& maker = maker_it->second;
      RefOrder& taker = *current_taker_;

      ASSERT_NE(maker.side, taker.side);
      ASSERT_EQ(trade->aggressor_side, taker.side);
      ASSERT_GE(maker.leaves_qty, trade->exec_qty);
      ASSERT_GE(taker.leaves_qty, trade->exec_qty);

      maker.leaves_qty -= trade->exec_qty;
      taker.leaves_qty -= trade->exec_qty;
      ASSERT_EQ(trade->maker_leaves_qty, maker.leaves_qty);
      ASSERT_EQ(trade->taker_leaves_qty, taker.leaves_qty);

      AdjustLevelQty(maker.side, maker.price, -trade->exec_qty);
      const auto qty = static_cast<std::uint64_t>(trade->exec_qty);
      if (maker.side == trading::Side::kBuy) {
        buy_exec_qty_ += qty;
      } else {
        sell_exec_qty_ += qty;
      }
      if (taker.side == trading::Side::kBuy) {
        buy_exec_qty_ += qty;
      } else {
        sell_exec_qty_ += qty;
      }
      if (maker.leaves_qty == 0) {
        RemoveLevelOrder(maker.side, maker.price);
        active_orders_.erase(maker_it);
      }
      ++trade_count_;
      return;
    }

    if (const auto* canceled =
            std::get_if<trading::OrderCanceledEvent>(&event)) {
      if (current_cmd_.cmd_type == trading::CmdType::kCancelOrder) {
        const auto it = active_orders_.find(canceled->order_id);
        ASSERT_NE(it, active_orders_.end());
        ASSERT_EQ(it->second.leaves_qty, canceled->canceled_qty);
        if (it->second.side == trading::Side::kBuy) {
          buy_canceled_qty_ +=
              static_cast<std::uint64_t>(canceled->canceled_qty);
        } else {
          sell_canceled_qty_ +=
              static_cast<std::uint64_t>(canceled->canceled_qty);
        }
        AdjustLevelQty(it->second.side, it->second.price,
                       -canceled->canceled_qty);
        RemoveLevelOrder(it->second.side, it->second.price);
        active_orders_.erase(it);
      } else {
        ASSERT_TRUE(current_taker_.has_value());
        ASSERT_EQ(current_taker_->leaves_qty, canceled->canceled_qty);
        if (current_taker_->side == trading::Side::kBuy) {
          buy_canceled_qty_ +=
              static_cast<std::uint64_t>(canceled->canceled_qty);
        } else {
          sell_canceled_qty_ +=
              static_cast<std::uint64_t>(canceled->canceled_qty);
        }
        current_taker_->leaves_qty = 0;
      }
      ++cancel_count_;
      return;
    }

    if (std::holds_alternative<trading::OrderRejectedEvent>(event)) {
      ++rejected_orders_;
    }
  }

  void OnL2Delta(const trading::L2LevelDelta&) {}

  void FinishCommand() {
    if (current_acked_ && current_taker_.has_value() &&
        current_taker_->leaves_qty > 0 &&
        current_cmd_.order_type == trading::OrderType::kLimit) {
      const RefOrder resting = *current_taker_;
      const auto [it, inserted] =
          active_orders_.emplace(current_cmd_.order_id, resting);
      ASSERT_TRUE(inserted);
      AddLevelOrder(resting.side, resting.price, resting.leaves_qty);
    }
  }

  template <typename Book>
  void VerifyBookInvariants(const Book& book, bool full_snapshot) const {
    const auto best_bid = book.BestBid();
    const auto best_ask = book.BestAsk();
    if (best_bid.has_value() && best_ask.has_value()) {
      ASSERT_LT(*best_bid, *best_ask);
    }
    ASSERT_EQ(book.ActiveOrderCount(), active_orders_.size());

    if (!full_snapshot) {
      return;
    }

    const auto book_bids = book.ExportL2Snapshot(trading::Side::kBuy);
    const auto book_asks = book.ExportL2Snapshot(trading::Side::kSell);
    ASSERT_EQ(book_bids.size(), bid_levels_.size());
    ASSERT_EQ(book_asks.size(), ask_levels_.size());

    std::size_t idx = 0;
    for (const auto& [price, level] : bid_levels_) {
      ASSERT_EQ(book_bids[idx].price, price);
      ASSERT_EQ(book_bids[idx].new_total_qty, level.total_qty);
      ASSERT_EQ(book_bids[idx].new_order_count, level.order_count);
      ++idx;
    }

    idx = 0;
    for (const auto& [price, level] : ask_levels_) {
      ASSERT_EQ(book_asks[idx].price, price);
      ASSERT_EQ(book_asks[idx].new_total_qty, level.total_qty);
      ASSERT_EQ(book_asks[idx].new_order_count, level.order_count);
      ++idx;
    }

    std::uint64_t buy_active_qty = 0;
    std::uint64_t sell_active_qty = 0;
    for (const auto& [id, order] : active_orders_) {
      static_cast<void>(id);
      if (order.side == trading::Side::kBuy) {
        buy_active_qty += static_cast<std::uint64_t>(order.leaves_qty);
      } else {
        sell_active_qty += static_cast<std::uint64_t>(order.leaves_qty);
      }
    }

    ASSERT_EQ(buy_exec_qty_, sell_exec_qty_);
    ASSERT_EQ(buy_acked_qty_,
              buy_exec_qty_ + buy_canceled_qty_ + buy_active_qty);
    ASSERT_EQ(sell_acked_qty_,
              sell_exec_qty_ + sell_canceled_qty_ + sell_active_qty);
  }

  [[nodiscard]] std::uint64_t trade_count() const noexcept {
    return trade_count_;
  }
  [[nodiscard]] std::uint64_t cancel_count() const noexcept {
    return cancel_count_;
  }
  [[nodiscard]] std::uint64_t acked_orders() const noexcept {
    return acked_orders_;
  }
  [[nodiscard]] std::uint64_t rejected_orders() const noexcept {
    return rejected_orders_;
  }

 private:
  void AddLevelOrder(trading::Side side, trading::Price price,
                     trading::Qty qty) {
    if (side == trading::Side::kBuy) {
      auto& lvl = bid_levels_[price];
      lvl.total_qty += qty;
      ++lvl.order_count;
    } else {
      auto& lvl = ask_levels_[price];
      lvl.total_qty += qty;
      ++lvl.order_count;
    }
  }

  void AdjustLevelQty(trading::Side side, trading::Price price,
                      trading::Qty delta) {
    if (side == trading::Side::kBuy) {
      auto it = bid_levels_.find(price);
      ASSERT_NE(it, bid_levels_.end());
      it->second.total_qty += delta;
      ASSERT_GE(it->second.total_qty, 0);
    } else {
      auto it = ask_levels_.find(price);
      ASSERT_NE(it, ask_levels_.end());
      it->second.total_qty += delta;
      ASSERT_GE(it->second.total_qty, 0);
    }
  }

  void RemoveLevelOrder(trading::Side side, trading::Price price) {
    if (side == trading::Side::kBuy) {
      auto it = bid_levels_.find(price);
      ASSERT_NE(it, bid_levels_.end());
      ASSERT_GT(it->second.order_count, 0U);
      --it->second.order_count;
      if (it->second.order_count == 0) {
        ASSERT_EQ(it->second.total_qty, 0);
        bid_levels_.erase(it);
      }
    } else {
      auto it = ask_levels_.find(price);
      ASSERT_NE(it, ask_levels_.end());
      ASSERT_GT(it->second.order_count, 0U);
      --it->second.order_count;
      if (it->second.order_count == 0) {
        ASSERT_EQ(it->second.total_qty, 0);
        ask_levels_.erase(it);
      }
    }
  }

  trading::OrderCommand current_cmd_{};
  std::optional<RefOrder> current_taker_;
  bool current_acked_{false};
  std::unordered_map<trading::OrderId, RefOrder> active_orders_;
  std::map<trading::Price, RefLevel, std::greater<trading::Price>> bid_levels_;
  std::map<trading::Price, RefLevel, std::less<trading::Price>> ask_levels_;
  std::uint64_t acked_orders_{0};
  std::uint64_t rejected_orders_{0};
  std::uint64_t trade_count_{0};
  std::uint64_t cancel_count_{0};
  std::uint64_t buy_acked_qty_{0};
  std::uint64_t sell_acked_qty_{0};
  std::uint64_t buy_canceled_qty_{0};
  std::uint64_t sell_canceled_qty_{0};
  std::uint64_t buy_exec_qty_{0};
  std::uint64_t sell_exec_qty_{0};
};

TEST(TcMallocNodeAllocatorTest, SatisfiesPolicyAndBasicLifecycle) {
  static_assert(matchcore::OrderNodeAllocatorPolicy<
                matchcore::TcMallocOrderNodeAllocator>);
  static_assert(
      noexcept(std::declval<matchcore::TcMallocOrderNodeAllocator&>()
                   .Acquire()));
  static_assert(
      noexcept(std::declval<matchcore::TcMallocOrderNodeAllocator&>()
                   .Release(nullptr)));

  matchcore::TcMallocOrderNodeAllocator allocator;
  allocator.Release(nullptr);

  matchcore::OrderNode* single = allocator.Acquire();
  ASSERT_NE(single, nullptr);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(single) %
                alignof(matchcore::OrderNode),
            0U);
  EXPECT_EQ(single->order_id, 0U);
  EXPECT_EQ(single->leaves_qty, 0);
  EXPECT_EQ(single->prev, nullptr);
  EXPECT_EQ(single->next, nullptr);
  EXPECT_EQ(single->level, nullptr);

  single->order_id = 42;
  single->price = 10050;
  single->leaves_qty = 100;
  allocator.Release(single);

  constexpr std::size_t kBatchSize = 1024;
  std::vector<matchcore::OrderNode*> nodes;
  std::unordered_set<matchcore::OrderNode*> unique_ptrs;
  nodes.reserve(kBatchSize);
  for (std::size_t i = 0; i < kBatchSize; ++i) {
    matchcore::OrderNode* node = allocator.Acquire();
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(node) %
                  alignof(matchcore::OrderNode),
              0U);
    node->order_id = i + 1;
    nodes.push_back(node);
    ASSERT_TRUE(unique_ptrs.insert(node).second);
  }
  for (std::size_t i = 0; i < kBatchSize; ++i) {
    EXPECT_EQ(nodes[i]->order_id, i + 1);
    allocator.Release(nodes[i]);
  }
  allocator.Release(nullptr);

  EXPECT_GT(te::mem::GetStats().os_allocated_bytes, 0U);
}

TEST(TcMallocOrderBookTest, BasicLifecycleAndCallAuctionWithDefaultResource) {
  {
    matchcore::TcMallocOrderBook<64> book{
        1, 1, te::mem::GetDefaultTcMallocResource()};
    SimpleCollector collector;

    ASSERT_TRUE(book.StageCallAuctionOrder(
        MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100,
                     10),
        1, collector));
    ASSERT_TRUE(book.StageCallAuctionOrder(
        MakeNewOrder(2, trading::Side::kSell, trading::OrderType::kLimit, 99,
                     6),
        2, collector));
    EXPECT_EQ(book.CrossCallAuction(100, 1000, collector), 6);
    EXPECT_EQ(book.ActiveOrderCount(), 1U);
    EXPECT_EQ(book.BestBid(), 100);
    EXPECT_EQ(book.BestAsk(), std::nullopt);

    ASSERT_TRUE(book.Process(
        MakeNewOrder(3, trading::Side::kSell, trading::OrderType::kLimit, 102,
                     15),
        collector));
    ASSERT_TRUE(book.Process(MakeCancelOrder(1), collector));
    EXPECT_EQ(book.ActiveOrderCount(), 1U);

    // 保留一条活跃挂单，验证 ReleaseAll 与析构释放路径幂等无泄漏。
    book.ReleaseAll();
    EXPECT_EQ(book.ActiveOrderCount(), 0U);
    book.ReleaseAll();

    ASSERT_TRUE(book.Process(
        MakeNewOrder(4, trading::Side::kBuy, trading::OrderType::kLimit, 98,
                     20),
        collector));
    EXPECT_EQ(book.ActiveOrderCount(), 1U);
  }
}

TEST(TcMallocOrderBookTest, DefaultOrderBookUnaffectedWhenEnabled) {
  matchcore::OrderBook<64> default_book{1};
  matchcore::TcMallocOrderBook<64> tc_book{
      1, 1, te::mem::GetDefaultTcMallocResource()};
  SimpleCollector default_collector;
  SimpleCollector tc_collector;

  const auto b1 = MakeNewOrder(1, trading::Side::kBuy,
                               trading::OrderType::kLimit, 100, 10);
  const auto s1 = MakeNewOrder(2, trading::Side::kSell,
                               trading::OrderType::kLimit, 101, 10);
  const auto b2 = MakeNewOrder(3, trading::Side::kBuy,
                               trading::OrderType::kLimit, 101, 4);

  ASSERT_TRUE(default_book.Process(b1, default_collector));
  ASSERT_TRUE(default_book.Process(s1, default_collector));
  ASSERT_TRUE(default_book.Process(b2, default_collector));

  ASSERT_TRUE(tc_book.Process(b1, tc_collector));
  ASSERT_TRUE(tc_book.Process(s1, tc_collector));
  ASSERT_TRUE(tc_book.Process(b2, tc_collector));

  EXPECT_EQ(default_book.ActiveOrderCount(), tc_book.ActiveOrderCount());
  EXPECT_EQ(default_book.BestBid(), tc_book.BestBid());
  EXPECT_EQ(default_book.BestAsk(), tc_book.BestAsk());
  EXPECT_EQ(default_collector.events.size(), tc_collector.events.size());
}

TEST(TcMallocOrderBookTest, HighVolumeMatchingMaintainsInvariants) {
  constexpr std::size_t kBookCapacity = 65'536;
  constexpr std::size_t kMaxActiveTarget = 40'000;
  te::mem::TcMallocResource resource;

  std::mt19937_64 rng(0x20261225ULL);
  std::uniform_int_distribution<int> action_dist(0, 99);
  std::uniform_int_distribution<int> side_dist(0, 1);
  std::uniform_int_distribution<trading::Price> price_dist(9900, 10100);
  std::uniform_int_distribution<trading::Qty> qty_dist(1, 50);

  InvariantTracker tracker;
  std::vector<trading::OrderId> cancel_candidates;
  cancel_candidates.reserve(kInvariantOrderCount);

  {
    matchcore::TcMallocOrderBook<kBookCapacity,
                                 matchcore::PriceLevelLayout::kSparseOrdered>
        book{1, 1, &resource};

    trading::OrderId next_order_id = 1;
    for (std::size_t step = 0; step < kInvariantOrderCount; ++step) {
      const bool must_cancel = book.ActiveOrderCount() >= kMaxActiveTarget;
      const bool try_cancel =
          must_cancel ||
          (!cancel_candidates.empty() && action_dist(rng) < 28);

      trading::OrderCommand cmd{};
      bool have_cancel = false;
      if (try_cancel) {
        while (!cancel_candidates.empty()) {
          const std::size_t pick = static_cast<std::size_t>(
              rng() % cancel_candidates.size());
          const trading::OrderId cancel_id = cancel_candidates[pick];
          cancel_candidates[pick] = cancel_candidates.back();
          cancel_candidates.pop_back();
          if (book.ContainsOrder(cancel_id)) {
            cmd = MakeCancelOrder(cancel_id);
            have_cancel = true;
            break;
          }
          if (!must_cancel) {
            break;
          }
        }
      }
      if (!have_cancel) {
        const auto side =
            side_dist(rng) == 0 ? trading::Side::kBuy : trading::Side::kSell;
        cmd = MakeNewOrder(next_order_id++, side, trading::OrderType::kLimit,
                           price_dist(rng), qty_dist(rng));
        cancel_candidates.push_back(cmd.order_id);
      }

      tracker.BeginCommand(cmd);
      const bool accepted = book.Process(cmd, tracker);
      ASSERT_TRUE(accepted);
      tracker.FinishCommand();

      const bool full_check =
          ((step + 1) % 2'500 == 0) || (step + 1 == kInvariantOrderCount);
      tracker.VerifyBookInvariants(book, full_check);
    }

    EXPECT_GT(tracker.acked_orders(), 0U);
    EXPECT_GT(tracker.trade_count(), 0U);
    EXPECT_GT(tracker.cancel_count(), 0U);
    EXPECT_EQ(tracker.rejected_orders(), 0U);
    EXPECT_GT(book.ActiveOrderCount(), 0U);
    EXPECT_GT(te::mem::GetStats().os_allocated_bytes, 0U);
    // 刻意在仍有活跃挂单与稀疏价位节点时析构，验证无泄漏。
  }
}

}  // namespace
