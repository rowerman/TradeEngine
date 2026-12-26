#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <type_traits>
#include <variant>
#include <vector>

#include "backtest/events.h"
#include "backtest/strategy.h"
#include "event_queue.h"

namespace {

using backtest::BarEvent;
using backtest::BookLevel;
using backtest::BookSnapshotEvent;
using backtest::CancelRequest;
using backtest::CompareEventKey;
using backtest::Event;
using backtest::EventPayload;
using backtest::EventPriority;
using backtest::EventQueue;
using backtest::FillEvent;
using backtest::IStrategy;
using backtest::IStrategyContext;
using backtest::kMaxBookDepth;
using backtest::OrderRequest;
using backtest::OrderStatus;
using backtest::OrderUpdateEvent;
using backtest::PreOpenRollEvent;
using backtest::PostCloseEodEvent;
using backtest::RejectReason;
using backtest::TimestampNs;
using backtest::TradeTickEvent;

static_assert(std::variant_size_v<EventPayload> == 9);

EventPayload MakeOrderPayload(trading::OrderId tag) {
  OrderRequest req;
  req.client_order_id = tag;
  req.qty = 100;
  return req;
}

Event MakeEvent(TimestampNs ts_ns, EventPriority priority,
                trading::OrderId tag) {
  Event event{};
  event.ts_ns = ts_ns;
  event.priority = priority;
  event.payload = MakeOrderPayload(tag);
  return event;
}

TEST(EventQueueTest, PriorityOrderAtEqualTimestamp) {
  EventQueue queue;
  constexpr TimestampNs kTs = 1'000;
  queue.Push(kTs, EventPriority::kPostCloseEod, MakeOrderPayload(6));
  queue.Push(kTs, EventPriority::kMarketTick, MakeOrderPayload(5));
  queue.Push(kTs, EventPriority::kOrderArrive, MakeOrderPayload(4));
  queue.Push(kTs, EventPriority::kCancelArrive, MakeOrderPayload(3));
  queue.Push(kTs, EventPriority::kReportDeliver, MakeOrderPayload(2));
  queue.Push(kTs, EventPriority::kPreOpenRoll, MakeOrderPayload(1));

  std::vector<EventPriority> actual;
  while (auto event = queue.Pop()) {
    actual.push_back(event->priority);
  }
  const std::vector<EventPriority> expected{
      EventPriority::kPreOpenRoll,   EventPriority::kReportDeliver,
      EventPriority::kCancelArrive,  EventPriority::kOrderArrive,
      EventPriority::kMarketTick,    EventPriority::kPostCloseEod,
  };
  EXPECT_EQ(actual, expected);
}

TEST(EventQueueTest, FifoTieBreakingBySeqAtEqualTimestampAndPriority) {
  EventQueue queue;
  constexpr TimestampNs kTs = 500;
  for (std::uint64_t i = 0; i < 4; ++i) {
    queue.Push(kTs, EventPriority::kOrderArrive, MakeOrderPayload(101 + i));
  }

  std::vector<trading::OrderId> tags;
  std::vector<std::uint64_t> seqs;
  while (auto event = queue.Pop()) {
    tags.push_back(
        std::get<OrderRequest>(event->payload).client_order_id);
    seqs.push_back(event->seq);
  }
  EXPECT_EQ(tags, (std::vector<trading::OrderId>{101, 102, 103, 104}));
  EXPECT_EQ(seqs, (std::vector<std::uint64_t>{0, 1, 2, 3}));
}

TEST(EventQueueTest, StrictTimestampOrderingDominatesPriorityAndSeq) {
  EventQueue queue;
  // Earliest timestamp has the lowest priority and largest seq.
  queue.Push(200, EventPriority::kPreOpenRoll, MakeOrderPayload(1));
  queue.Push(100, EventPriority::kPostCloseEod, MakeOrderPayload(2));
  queue.Push(150, EventPriority::kReportDeliver, MakeOrderPayload(3));
  queue.Push(100, EventPriority::kPreOpenRoll, MakeOrderPayload(4));

  std::vector<EventPriority> priorities;
  std::vector<TimestampNs> timestamps;
  while (auto event = queue.Pop()) {
    priorities.push_back(event->priority);
    timestamps.push_back(event->ts_ns);
  }
  EXPECT_EQ(timestamps, (std::vector<TimestampNs>{100, 100, 150, 200}));
  EXPECT_EQ(priorities,
            (std::vector<EventPriority>{
                EventPriority::kPreOpenRoll, EventPriority::kPostCloseEod,
                EventPriority::kReportDeliver, EventPriority::kPreOpenRoll}));
}

TEST(EventQueueTest, ZeroLatencyOrderAndCancelAtTickTimestamp) {
  EventQueue queue;
  constexpr TimestampNs kTs = 1'000;

  BookSnapshotEvent book;
  book.symbol = 7;
  book.ts_ns = kTs;
  book.bid_count = 1;
  book.bids[0] = BookLevel{100'000, 500};

  CancelRequest cancel;
  cancel.client_order_id = 11;
  cancel.symbol = 7;
  cancel.submit_ts_ns = kTs;

  OrderRequest order;
  order.client_order_id = 12;
  order.symbol = 7;
  order.qty = 200;
  order.submit_ts_ns = kTs;

  TradeTickEvent second_tick;
  second_tick.symbol = 7;
  second_tick.ts_ns = kTs;
  second_tick.price = 101'000;
  second_tick.qty = 100;

  queue.Push(kTs, EventPriority::kMarketTick, book);          // seq 0
  queue.Push(kTs, EventPriority::kMarketTick, second_tick);   // seq 1

  // Dispatch the triggering book first, matching the real engine: the
  // strategy observes the book (seq 0) before issuing zero-latency actions.
  std::optional<Event> first = queue.Pop();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->priority, EventPriority::kMarketTick);
  EXPECT_EQ(first->seq, 0U);
  EXPECT_TRUE(std::holds_alternative<BookSnapshotEvent>(first->payload));

  // Zero-latency cancel/order created while processing the book above.
  queue.Push(kTs, EventPriority::kCancelArrive, cancel);  // seq 2
  queue.Push(kTs, EventPriority::kOrderArrive, order);    // seq 3

  // Causal preemption over the unpopped second_tick (seq 1): the order/cancel
  // carry larger seqs than the triggering book (seq 0), and their higher
  // priority places them ahead of the unprocessed market tick at kTs.
  std::optional<Event> second = queue.Pop();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->priority, EventPriority::kCancelArrive);
  EXPECT_EQ(second->seq, 2U);
  EXPECT_GT(second->seq, first->seq);
  EXPECT_TRUE(std::holds_alternative<CancelRequest>(second->payload));

  std::optional<Event> third = queue.Pop();
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(third->priority, EventPriority::kOrderArrive);
  EXPECT_EQ(third->seq, 3U);
  EXPECT_GT(third->seq, second->seq);
  EXPECT_TRUE(std::holds_alternative<OrderRequest>(third->payload));

  std::optional<Event> fourth = queue.Pop();
  ASSERT_TRUE(fourth.has_value());
  EXPECT_EQ(fourth->priority, EventPriority::kMarketTick);
  EXPECT_EQ(fourth->seq, 1U);
  EXPECT_TRUE(std::holds_alternative<TradeTickEvent>(fourth->payload));

  EXPECT_FALSE(queue.Pop().has_value());
}

TEST(EventQueueTest, RepeatedRunsAreBitForBitDeterministic) {
  struct DequeuedKey {
    TimestampNs ts_ns;
    EventPriority priority;
    std::uint64_t seq;
    trading::OrderId tag;
    bool operator==(const DequeuedKey&) const = default;
  };

  auto run_once = []() {
    EventQueue queue;
    std::vector<DequeuedKey> output;
    for (std::uint64_t i = 0; i < 120; ++i) {
      const TimestampNs ts = 1'000 + ((i * 37) % 23) * 10;
      const auto priority =
          static_cast<EventPriority>((i * 5 + 3) % 6);
      queue.Push(ts, priority, MakeOrderPayload(i + 1));
    }
    for (std::uint64_t i = 0; i < 30; ++i) {
      Event event{};
      event.ts_ns = 1'000 + ((i * 53) % 19) * 10;
      event.priority = static_cast<EventPriority>((i * 7 + 1) % 6);
      event.seq = 999'999;  // Must be overwritten by EventQueue::Push.
      event.payload = MakeOrderPayload(1'000 + i);
      queue.Push(event);
    }
    while (auto event = queue.Pop()) {
      const auto& req = std::get<OrderRequest>(event->payload);
      output.push_back(DequeuedKey{
          event->ts_ns, event->priority, event->seq, req.client_order_id});
    }
    return output;
  };

  const std::vector<DequeuedKey> baseline = run_once();
  ASSERT_EQ(baseline.size(), 150U);
  for (std::size_t i = 1; i < baseline.size(); ++i) {
    const DequeuedKey& prev = baseline[i - 1];
    const DequeuedKey& curr = baseline[i];
    EXPECT_FALSE(curr.ts_ns < prev.ts_ns);
    if (curr.ts_ns == prev.ts_ns) {
      EXPECT_FALSE(static_cast<std::uint8_t>(curr.priority) <
                   static_cast<std::uint8_t>(prev.priority));
      if (curr.priority == prev.priority) {
        EXPECT_GT(curr.seq, prev.seq);
      }
    }
  }
  for (int run = 0; run < 100; ++run) {
    EXPECT_EQ(run_once(), baseline);
  }
}

TEST(EventQueueTest, EmptySizeClearPopAndTopOnEmpty) {
  EventQueue queue;
  EXPECT_TRUE(queue.Empty());
  EXPECT_EQ(queue.Size(), 0U);
  EXPECT_EQ(queue.Top(), nullptr);
  EXPECT_FALSE(queue.Pop().has_value());
  EXPECT_EQ(queue.NextSeq(), 0U);

  queue.Push(10, EventPriority::kMarketTick, MakeOrderPayload(1));
  EXPECT_FALSE(queue.Empty());
  EXPECT_EQ(queue.Size(), 1U);
  EXPECT_EQ(queue.NextSeq(), 1U);
  ASSERT_NE(queue.Top(), nullptr);
  EXPECT_EQ(queue.Top()->ts_ns, 10U);

  queue.Push(5, EventPriority::kMarketTick, MakeOrderPayload(2));
  EXPECT_EQ(queue.Size(), 2U);
  EXPECT_EQ(queue.NextSeq(), 2U);
  ASSERT_NE(queue.Top(), nullptr);
  EXPECT_EQ(queue.Top()->ts_ns, 5U);
  EXPECT_EQ(queue.Top()->seq, 1U);

  queue.Clear();
  EXPECT_TRUE(queue.Empty());
  EXPECT_EQ(queue.Size(), 0U);
  EXPECT_EQ(queue.Top(), nullptr);
  EXPECT_EQ(queue.NextSeq(), 0U);

  queue.Push(1, EventPriority::kPreOpenRoll, MakeOrderPayload(3));
  auto popped = queue.Pop();
  ASSERT_TRUE(popped.has_value());
  EXPECT_EQ(popped->seq, 0U);
  EXPECT_EQ(popped->ts_ns, 1U);
}

TEST(EventQueueTest, PushEventOverwritesCallerSequence) {
  EventQueue queue;
  Event first = MakeEvent(100, EventPriority::kPostCloseEod, 1);
  first.seq = 42;
  queue.Push(first);
  Event second = MakeEvent(50, EventPriority::kPreOpenRoll, 2);
  second.seq = 7;
  queue.Push(second);

  EXPECT_EQ(queue.NextSeq(), 2U);
  auto popped_first = queue.Pop();
  ASSERT_TRUE(popped_first.has_value());
  EXPECT_EQ(popped_first->ts_ns, 50U);
  EXPECT_EQ(popped_first->seq, 1U);
  auto popped_second = queue.Pop();
  ASSERT_TRUE(popped_second.has_value());
  EXPECT_EQ(popped_second->ts_ns, 100U);
  EXPECT_EQ(popped_second->seq, 0U);
}

TEST(EventQueueTest, EventKeyComparatorMatchesTotalOrder) {
  Event lhs = MakeEvent(10, EventPriority::kMarketTick, 1);
  lhs.seq = 2;
  Event rhs = MakeEvent(10, EventPriority::kMarketTick, 2);
  rhs.seq = 3;
  EXPECT_TRUE(CompareEventKey(lhs, rhs));
  EXPECT_FALSE(CompareEventKey(rhs, lhs));

  Event earlier_ts = MakeEvent(9, EventPriority::kPostCloseEod, 3);
  earlier_ts.seq = 99;
  Event later_ts = MakeEvent(10, EventPriority::kPreOpenRoll, 4);
  later_ts.seq = 0;
  EXPECT_TRUE(CompareEventKey(earlier_ts, later_ts));
  EXPECT_FALSE(CompareEventKey(later_ts, earlier_ts));

  Event same_key = lhs;
  EXPECT_FALSE(CompareEventKey(lhs, same_key));
  EXPECT_FALSE(CompareEventKey(same_key, lhs));
}

class MockStrategyContext final : public IStrategyContext {
 public:
  trading::OrderId SubmitOrder(const OrderRequest& req) override {
    if (req.qty <= 0) {
      return 0;
    }
    OrderRequest stored = req;
    stored.client_order_id = next_order_id++;
    submitted.push_back(stored);
    return stored.client_order_id;
  }

  bool CancelOrder(trading::OrderId client_order_id) override {
    if (client_order_id == 0) {
      return false;
    }
    cancelled.push_back(client_order_id);
    return true;
  }

  TimestampNs NowNs() const noexcept override { return now_ns; }

  trading::OrderId next_order_id{1};
  TimestampNs now_ns{0};
  std::vector<OrderRequest> submitted;
  std::vector<trading::OrderId> cancelled;
};

class MockStrategy final : public IStrategy {
 public:
  void OnStart(IStrategyContext& ctx) override {
    ++started;
    observed_now_ns = ctx.NowNs();
  }

  void OnPreOpen(const PreOpenRollEvent& roll, IStrategyContext&) override {
    ++pre_opens;
    last_pre_open_day_key = roll.trading_day_key;
  }

  void OnBook(const BookSnapshotEvent& book,
              IStrategyContext& ctx) override {
    ++books;
    last_bid_count = book.bid_count;
    OrderRequest req;
    req.symbol = book.symbol;
    req.side = trading::Side::kBuy;
    req.order_type = trading::OrderType::kLimit;
    req.price = book.bids[0].price;
    req.qty = 100;
    req.submit_ts_ns = book.ts_ns;
    submitted_order_id = ctx.SubmitOrder(req);
  }

  void OnTrade(const TradeTickEvent& trade,
               IStrategyContext& ctx) override {
    ++trades;
    last_trade_price = trade.price;
    cancelled_ok = ctx.CancelOrder(1);
  }

  void OnBar(const BarEvent& bar, IStrategyContext&) override {
    ++bars;
    last_bar_close = bar.close;
  }

  void OnOrderUpdate(const OrderUpdateEvent& update,
                     IStrategyContext&) override {
    ++updates;
    last_order_status = update.status;
    last_reject_reason = update.reject_reason;
  }

  void OnFill(const FillEvent& fill, IStrategyContext&) override {
    ++fills;
    last_fill_qty = fill.fill_qty;
  }

  void OnEndOfDay(const PostCloseEodEvent& eod, IStrategyContext&) override {
    ++eod_count;
    last_trading_day_key = eod.trading_day_key;
  }

  void OnStop(IStrategyContext&) override { ++stopped; }

  int started{0};
  int pre_opens{0};
  int books{0};
  int trades{0};
  int bars{0};
  int updates{0};
  int fills{0};
  int eod_count{0};
  int stopped{0};
  TimestampNs observed_now_ns{0};
  std::uint32_t last_pre_open_day_key{0};
  std::uint8_t last_bid_count{0};
  trading::OrderId submitted_order_id{0};
  trading::Price last_trade_price{0};
  bool cancelled_ok{false};
  trading::Price last_bar_close{0};
  OrderStatus last_order_status{OrderStatus::kPendingNew};
  RejectReason last_reject_reason{RejectReason::kNone};
  trading::Qty last_fill_qty{0};
  std::uint32_t last_trading_day_key{0};
};

class BarOnlyStrategy final : public IStrategy {
 public:
  void OnBar(const BarEvent&, IStrategyContext&) override { ++bars; }
  int bars{0};
};

static_assert(std::has_virtual_destructor_v<IStrategyContext>);
static_assert(std::has_virtual_destructor_v<IStrategy>);
static_assert(std::is_abstract_v<IStrategyContext>);

TEST(StrategyContractTest, MockStrategyCoversAllCallbacksAndContext) {
  MockStrategyContext ctx;
  ctx.now_ns = 123;
  MockStrategy strategy;

  strategy.OnStart(ctx);

  PreOpenRollEvent roll;
  roll.trading_day_key = 20261226;
  roll.ts_ns = 150;
  strategy.OnPreOpen(roll, ctx);

  BookSnapshotEvent book;
  book.symbol = 3;
  book.ts_ns = 200;
  book.bid_count = 1;
  book.asks[0] = BookLevel{101'000, 300};
  book.bids[0] = BookLevel{100'000, 500};
  strategy.OnBook(book, ctx);

  TradeTickEvent trade;
  trade.symbol = 3;
  trade.ts_ns = 210;
  trade.price = 100'500;
  trade.qty = 100;
  trade.aggressor_side = trading::Side::kBuy;
  strategy.OnTrade(trade, ctx);

  BarEvent bar;
  bar.symbol = 3;
  bar.ts_ns = 300;
  bar.open = 99'000;
  bar.high = 102'000;
  bar.low = 98'000;
  bar.close = 101'500;
  bar.volume = 10'000;
  bar.vwap = 100'200;
  bar.limit_up = 110'000;
  bar.limit_down = 90'000;
  strategy.OnBar(bar, ctx);

  OrderUpdateEvent update;
  update.client_order_id = 1;
  update.symbol = 3;
  update.status = OrderStatus::kRejected;
  update.leaves_qty = 0;
  update.cum_qty = 0;
  update.reject_reason = RejectReason::kPriceOutOfLimit;
  update.ts_ns = 310;
  strategy.OnOrderUpdate(update, ctx);

  FillEvent fill;
  fill.client_order_id = 1;
  fill.trade_id = 9;
  fill.symbol = 3;
  fill.side = trading::Side::kBuy;
  fill.fill_price = 100'000;
  fill.fill_qty = 100;
  // 50'000 fixed-point units = 5.00 yuan at kPriceScale = 10'000.
  fill.fee = 50'000;
  fill.stamp_tax = 0;
  fill.ts_ns = 320;
  strategy.OnFill(fill, ctx);

  PostCloseEodEvent eod;
  eod.trading_day_key = 20261226;
  eod.ts_ns = 400;
  strategy.OnEndOfDay(eod, ctx);

  strategy.OnStop(ctx);

  EXPECT_EQ(strategy.started, 1);
  EXPECT_EQ(strategy.pre_opens, 1);
  EXPECT_EQ(strategy.books, 1);
  EXPECT_EQ(strategy.trades, 1);
  EXPECT_EQ(strategy.bars, 1);
  EXPECT_EQ(strategy.updates, 1);
  EXPECT_EQ(strategy.fills, 1);
  EXPECT_EQ(strategy.eod_count, 1);
  EXPECT_EQ(strategy.stopped, 1);

  EXPECT_EQ(strategy.observed_now_ns, 123U);
  EXPECT_EQ(strategy.last_pre_open_day_key, 20261226U);
  EXPECT_EQ(strategy.last_bid_count, 1U);
  EXPECT_EQ(strategy.submitted_order_id, 1U);
  EXPECT_EQ(strategy.last_trade_price, 100'500);
  EXPECT_TRUE(strategy.cancelled_ok);
  EXPECT_EQ(strategy.last_bar_close, 101'500);
  EXPECT_EQ(strategy.last_order_status, OrderStatus::kRejected);
  EXPECT_EQ(strategy.last_reject_reason, RejectReason::kPriceOutOfLimit);
  EXPECT_EQ(strategy.last_fill_qty, 100);
  EXPECT_EQ(strategy.last_trading_day_key, 20261226U);

  ASSERT_EQ(ctx.submitted.size(), 1U);
  EXPECT_EQ(ctx.submitted[0].client_order_id, 1U);
  EXPECT_EQ(ctx.submitted[0].price, 100'000);
  EXPECT_EQ(ctx.submitted[0].symbol, 3U);
  EXPECT_EQ(ctx.cancelled, (std::vector<trading::OrderId>{1}));

  OrderRequest invalid;
  invalid.qty = 0;
  EXPECT_EQ(ctx.SubmitOrder(invalid), 0U);
  EXPECT_FALSE(ctx.CancelOrder(0));
}

TEST(StrategyContractTest, DefaultCallbacksAllowMinimalStrategy) {
  MockStrategyContext ctx;
  BarOnlyStrategy strategy;
  BarEvent bar;
  bar.close = 123'400;
  strategy.OnBook(BookSnapshotEvent{}, ctx);
  strategy.OnTrade(TradeTickEvent{}, ctx);
  strategy.OnBar(bar, ctx);
  strategy.OnEndOfDay(PostCloseEodEvent{}, ctx);
  EXPECT_EQ(strategy.bars, 1);
}

TEST(EventQueueTest, PayloadVariantHoldsAllEventTypes) {
  Event event{};
  event.payload = PreOpenRollEvent{};
  EXPECT_TRUE(std::holds_alternative<PreOpenRollEvent>(event.payload));
  event.payload = OrderUpdateEvent{};
  EXPECT_TRUE(std::holds_alternative<OrderUpdateEvent>(event.payload));
  event.payload = FillEvent{};
  EXPECT_TRUE(std::holds_alternative<FillEvent>(event.payload));
  event.payload = CancelRequest{};
  EXPECT_TRUE(std::holds_alternative<CancelRequest>(event.payload));
  event.payload = OrderRequest{};
  EXPECT_TRUE(std::holds_alternative<OrderRequest>(event.payload));
  event.payload = BookSnapshotEvent{};
  EXPECT_TRUE(std::holds_alternative<BookSnapshotEvent>(event.payload));
  event.payload = TradeTickEvent{};
  EXPECT_TRUE(std::holds_alternative<TradeTickEvent>(event.payload));
  event.payload = BarEvent{};
  EXPECT_TRUE(std::holds_alternative<BarEvent>(event.payload));
  event.payload = PostCloseEodEvent{};
  EXPECT_TRUE(std::holds_alternative<PostCloseEodEvent>(event.payload));
  EXPECT_EQ(kMaxBookDepth, 10U);
}

}  // namespace
