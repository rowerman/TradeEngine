#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "backtest/events.h"
#include "event_queue.h"
#include "latency_model.h"
#include "matching_simulator.h"

namespace {

using backtest::CancelRequest;
using backtest::EventPriority;
using backtest::EventQueue;
using backtest::FillEvent;
using backtest::LatencyConfig;
using backtest::LatencyModel;
using backtest::MatchingSimulator;
using backtest::OrderRequest;
using backtest::OrderStatus;
using backtest::OrderUpdateEvent;
using backtest::RejectReason;
using backtest::SaturatingAddTsNs;
using backtest::SimOrder;
using backtest::TimestampNs;
using backtest::TradeTickEvent;

constexpr TimestampNs kMs = 1'000'000;
constexpr trading::SymbolId kSym = 7;
constexpr trading::Price kPrice = 100'000;

OrderRequest MakeLimitOrder(trading::Side side, trading::Price price,
                            trading::Qty qty, trading::SymbolId symbol = kSym) {
  OrderRequest req;
  req.symbol = symbol;
  req.side = side;
  req.order_type = trading::OrderType::kLimit;
  req.price = price;
  req.qty = qty;
  return req;
}

TradeTickEvent MakeTick(TimestampNs ts_ns, trading::Price price,
                        trading::Qty qty, trading::SymbolId symbol = kSym) {
  TradeTickEvent tick;
  tick.symbol = symbol;
  tick.ts_ns = ts_ns;
  tick.price = price;
  tick.qty = qty;
  return tick;
}

TEST(LatencyModelTest, ZeroLatencyIsIdentity) {
  const LatencyModel model;
  EXPECT_EQ(model.Config().order_latency_ns, 0U);
  EXPECT_EQ(model.Config().report_latency_ns, 0U);
  EXPECT_EQ(model.OrderArrivalTs(0), 0U);
  EXPECT_EQ(model.OrderArrivalTs(123'456), 123'456U);
  EXPECT_EQ(model.CancelArrivalTs(123'456), 123'456U);
  EXPECT_EQ(model.ReportDeliveryTs(123'456), 123'456U);
}

TEST(LatencyModelTest, ConfiguredOrderAndReportLatency) {
  const LatencyModel model(
      LatencyConfig{5 * kMs, 3 * kMs});
  EXPECT_EQ(model.Config().order_latency_ns, 5 * kMs);
  EXPECT_EQ(model.Config().report_latency_ns, 3 * kMs);
  EXPECT_EQ(model.OrderArrivalTs(0), 5 * kMs);
  EXPECT_EQ(model.CancelArrivalTs(0), 5 * kMs);
  EXPECT_EQ(model.ReportDeliveryTs(0), 3 * kMs);
  EXPECT_EQ(model.OrderArrivalTs(1'000), 5 * kMs + 1'000);
  EXPECT_EQ(model.CancelArrivalTs(1'000), 5 * kMs + 1'000);
  EXPECT_EQ(model.ReportDeliveryTs(1'000), 3 * kMs + 1'000);
}

TEST(LatencyModelTest, SaturatingAddPreventsUint64Overflow) {
  constexpr TimestampNs kMax = std::numeric_limits<TimestampNs>::max();
  EXPECT_EQ(SaturatingAddTsNs(0, 0), 0U);
  EXPECT_EQ(SaturatingAddTsNs(100, 50), 150U);
  EXPECT_EQ(SaturatingAddTsNs(kMax, 0), kMax);
  EXPECT_EQ(SaturatingAddTsNs(kMax, 1), kMax);
  EXPECT_EQ(SaturatingAddTsNs(kMax - 5, 5), kMax);
  EXPECT_EQ(SaturatingAddTsNs(kMax - 5, 6), kMax);
  EXPECT_EQ(SaturatingAddTsNs(kMax - 10, 10), kMax);

  const LatencyModel model(LatencyConfig{5 * kMs, 3 * kMs});
  EXPECT_EQ(model.OrderArrivalTs(kMax), kMax);
  EXPECT_EQ(model.OrderArrivalTs(kMax - 1), kMax);
  EXPECT_EQ(model.OrderArrivalTs(kMax - 5 * kMs), kMax);
  EXPECT_EQ(model.OrderArrivalTs(kMax - 5 * kMs - 1), kMax - 1);
  EXPECT_EQ(model.CancelArrivalTs(kMax), kMax);
  EXPECT_EQ(model.CancelArrivalTs(kMax - 1), kMax);
  EXPECT_EQ(model.ReportDeliveryTs(kMax), kMax);
  EXPECT_EQ(model.ReportDeliveryTs(kMax - 1), kMax);

  const LatencyModel max_model(LatencyConfig{kMax, kMax});
  EXPECT_EQ(max_model.OrderArrivalTs(0), kMax);
  EXPECT_EQ(max_model.OrderArrivalTs(1), kMax);
  EXPECT_EQ(max_model.CancelArrivalTs(1), kMax);
  EXPECT_EQ(max_model.ReportDeliveryTs(0), kMax);
  EXPECT_EQ(max_model.ReportDeliveryTs(1), kMax);
}

TEST(LatencyModelTest, FiveMsOrderLatencyBlocksEarlierTicksThenFills) {
  constexpr TimestampNs kOrderLatency = 5 * kMs;
  constexpr TimestampNs kReportLatency = 3 * kMs;
  EventQueue queue;
  MatchingSimulator sim(queue,
                        LatencyModel(LatencyConfig{kOrderLatency,
                                                   kReportLatency}));

  const trading::OrderId id =
      sim.SubmitOrder(MakeLimitOrder(trading::Side::kBuy, kPrice, 100), 0);
  ASSERT_EQ(id, 1U);

  queue.Push(2 * kMs, EventPriority::kMarketTick,
             MakeTick(2 * kMs, kPrice, 100));
  queue.Push(4'999'999, EventPriority::kMarketTick,
             MakeTick(4'999'999, kPrice, 100));
  queue.Push(5 * kMs, EventPriority::kMarketTick,
             MakeTick(5 * kMs, kPrice, 100));

  std::vector<std::pair<TimestampNs, std::size_t>> tick_fill_counts;
  std::vector<FillEvent> fills;
  std::vector<OrderUpdateEvent> updates;

  while (auto event = queue.Pop()) {
    if (auto* req = std::get_if<OrderRequest>(&event->payload)) {
      EXPECT_EQ(event->ts_ns, 5 * kMs);
      EXPECT_EQ(event->priority, EventPriority::kOrderArrive);
      sim.ProcessOrderArrival(*req, event->ts_ns);
    } else if (auto* tick = std::get_if<TradeTickEvent>(&event->payload)) {
      EXPECT_EQ(event->priority, EventPriority::kMarketTick);
      const std::size_t count = sim.OnTradeTick(*tick);
      tick_fill_counts.emplace_back(tick->ts_ns, count);
    } else if (auto* fill = std::get_if<FillEvent>(&event->payload)) {
      EXPECT_EQ(event->priority, EventPriority::kReportDeliver);
      EXPECT_EQ(fill->ts_ns, event->ts_ns);
      fills.push_back(*fill);
    } else if (auto* update = std::get_if<OrderUpdateEvent>(&event->payload)) {
      EXPECT_EQ(event->priority, EventPriority::kReportDeliver);
      EXPECT_EQ(update->ts_ns, event->ts_ns);
      updates.push_back(*update);
    } else {
      FAIL() << "unexpected event payload";
    }
  }

  ASSERT_EQ(tick_fill_counts.size(), 3U);
  EXPECT_EQ(tick_fill_counts[0].first, 2 * kMs);
  EXPECT_EQ(tick_fill_counts[0].second, 0U);
  EXPECT_EQ(tick_fill_counts[1].first, 4'999'999U);
  EXPECT_EQ(tick_fill_counts[1].second, 0U);
  EXPECT_EQ(tick_fill_counts[2].first, 5 * kMs);
  EXPECT_EQ(tick_fill_counts[2].second, 1U);

  ASSERT_EQ(fills.size(), 1U);
  EXPECT_EQ(fills[0].client_order_id, 1U);
  EXPECT_EQ(fills[0].trade_id, 1U);
  EXPECT_EQ(fills[0].symbol, kSym);
  EXPECT_EQ(fills[0].fill_price, kPrice);
  EXPECT_EQ(fills[0].fill_qty, 100);
  EXPECT_EQ(fills[0].ts_ns, 5 * kMs + kReportLatency);

  ASSERT_EQ(updates.size(), 2U);
  EXPECT_EQ(updates[0].status, OrderStatus::kNew);
  EXPECT_EQ(updates[0].leaves_qty, 100);
  EXPECT_EQ(updates[0].cum_qty, 0);
  EXPECT_EQ(updates[0].ts_ns, 5 * kMs + kReportLatency);
  EXPECT_EQ(updates[1].status, OrderStatus::kFilled);
  EXPECT_EQ(updates[1].leaves_qty, 0);
  EXPECT_EQ(updates[1].cum_qty, 100);
  EXPECT_EQ(updates[1].ts_ns, 5 * kMs + kReportLatency);

  const SimOrder* order = sim.FindOrder(id);
  ASSERT_NE(order, nullptr);
  EXPECT_EQ(order->status, OrderStatus::kFilled);
  EXPECT_EQ(order->cum_qty, 100);
  EXPECT_EQ(order->leaves_qty, 0);
  EXPECT_EQ(order->arrival_ts_ns, 5 * kMs);
}

enum class StepKind {
  kOrderArrive,
  kCancelArrive,
  kMarketTick,
  kFill,
  kOrderUpdate,
};

struct Step {
  TimestampNs ts_ns{0};
  EventPriority priority{EventPriority::kMarketTick};
  StepKind kind{StepKind::kOrderArrive};
  OrderStatus status{OrderStatus::kPendingNew};
  RejectReason reason{RejectReason::kNone};
  trading::Qty cum_qty{0};
  trading::Qty leaves_qty{0};
  trading::Qty fill_qty{0};
  bool operator==(const Step&) const = default;
};

Step MakeStep(TimestampNs ts_ns, EventPriority priority, StepKind kind,
              OrderStatus status = OrderStatus::kPendingNew,
              RejectReason reason = RejectReason::kNone,
              trading::Qty cum_qty = 0, trading::Qty leaves_qty = 0) {
  Step step;
  step.ts_ns = ts_ns;
  step.priority = priority;
  step.kind = kind;
  step.status = status;
  step.reason = reason;
  step.cum_qty = cum_qty;
  step.leaves_qty = leaves_qty;
  return step;
}

Step MakeFillStep(TimestampNs ts_ns, trading::Qty fill_qty) {
  Step step;
  step.ts_ns = ts_ns;
  step.priority = EventPriority::kReportDeliver;
  step.kind = StepKind::kFill;
  step.fill_qty = fill_qty;
  return step;
}

TEST(MatchingSimulatorTest, CancelArrivesAfterFillDoesNotOverwriteTerminal) {
  constexpr TimestampNs kOrderLatency = 5 * kMs;
  constexpr TimestampNs kReportLatency = 2 * kMs;
  EventQueue queue;
  MatchingSimulator sim(queue,
                        LatencyModel(LatencyConfig{kOrderLatency,
                                                   kReportLatency}));

  const trading::OrderId id = sim.SubmitOrder(
      MakeLimitOrder(trading::Side::kBuy, kPrice, 100), 0);
  ASSERT_EQ(id, 1U);

  // Market fills the resting order at t=10ms while the cancel is in flight.
  queue.Push(10 * kMs, EventPriority::kMarketTick,
             MakeTick(10 * kMs, kPrice, 100));

  std::vector<Step> trace;
  bool cancel_sent = false;
  while (auto event = queue.Pop()) {
    if (auto* req = std::get_if<OrderRequest>(&event->payload)) {
      trace.push_back(
          MakeStep(event->ts_ns, event->priority, StepKind::kOrderArrive));
      EXPECT_EQ(req->client_order_id, 1U);
      EXPECT_EQ(req->submit_ts_ns, 0U);
      sim.ProcessOrderArrival(*req, event->ts_ns);
    } else if (auto* cancel = std::get_if<CancelRequest>(&event->payload)) {
      trace.push_back(
          MakeStep(event->ts_ns, event->priority, StepKind::kCancelArrive));
      EXPECT_EQ(cancel->client_order_id, 1U);
      EXPECT_EQ(cancel->symbol, kSym);
      EXPECT_EQ(cancel->submit_ts_ns, 7 * kMs);
      sim.ProcessCancelArrival(*cancel, event->ts_ns);
    } else if (auto* tick = std::get_if<TradeTickEvent>(&event->payload)) {
      trace.push_back(
          MakeStep(event->ts_ns, event->priority, StepKind::kMarketTick));
      EXPECT_EQ(sim.OnTradeTick(*tick), 1U);
    } else if (auto* fill = std::get_if<FillEvent>(&event->payload)) {
      trace.push_back(MakeFillStep(event->ts_ns, fill->fill_qty));
      EXPECT_EQ(fill->ts_ns, event->ts_ns);
      EXPECT_EQ(fill->client_order_id, 1U);
      EXPECT_EQ(fill->fill_price, kPrice);
      EXPECT_EQ(fill->fill_qty, 100);
    } else if (auto* update = std::get_if<OrderUpdateEvent>(&event->payload)) {
      trace.push_back(MakeStep(event->ts_ns, event->priority,
                               StepKind::kOrderUpdate, update->status,
                               update->reject_reason, update->cum_qty,
                               update->leaves_qty));
      EXPECT_EQ(update->ts_ns, event->ts_ns);
      if (update->status == OrderStatus::kNew && !cancel_sent) {
        // Strategy learns kNew at t=7ms and sends cancel at t=7ms; cancel
        // arrives at exchange at t=12ms.
        cancel_sent = true;
        EXPECT_EQ(event->ts_ns, 7 * kMs);
        EXPECT_TRUE(sim.SubmitCancel(id, event->ts_ns));
      }
    } else {
      FAIL() << "unexpected event payload";
    }
  }
  EXPECT_TRUE(cancel_sent);

  const std::vector<Step> expected{
      MakeStep(5 * kMs, EventPriority::kOrderArrive,
               StepKind::kOrderArrive),
      MakeStep(7 * kMs, EventPriority::kReportDeliver,
               StepKind::kOrderUpdate, OrderStatus::kNew, RejectReason::kNone,
               0, 100),
      MakeStep(10 * kMs, EventPriority::kMarketTick, StepKind::kMarketTick),
      MakeFillStep(12 * kMs, 100),
      MakeStep(12 * kMs, EventPriority::kReportDeliver,
               StepKind::kOrderUpdate, OrderStatus::kFilled,
               RejectReason::kNone, 100, 0),
      MakeStep(12 * kMs, EventPriority::kCancelArrive,
               StepKind::kCancelArrive),
      MakeStep(14 * kMs, EventPriority::kReportDeliver,
               StepKind::kOrderUpdate, OrderStatus::kRejected,
               RejectReason::kOrderNotFound, 100, 0),
  };
  EXPECT_EQ(trace, expected);

  const SimOrder* order = sim.FindOrder(id);
  ASSERT_NE(order, nullptr);
  EXPECT_EQ(order->status, OrderStatus::kFilled);
  EXPECT_EQ(order->cum_qty, 100);
  EXPECT_EQ(order->leaves_qty, 0);
  EXPECT_EQ(sim.NextOrderId(), 2U);
  EXPECT_EQ(sim.NextTradeId(), 2U);
}

TEST(MatchingSimulatorTest, CancelBeforeFillPreventsExecution) {
  constexpr TimestampNs kOrderLatency = 5 * kMs;
  constexpr TimestampNs kReportLatency = 2 * kMs;
  EventQueue queue;
  MatchingSimulator sim(queue,
                        LatencyModel(LatencyConfig{kOrderLatency,
                                                   kReportLatency}));

  const trading::OrderId id = sim.SubmitOrder(
      MakeLimitOrder(trading::Side::kBuy, kPrice, 100), 0);
  ASSERT_TRUE(sim.SubmitCancel(id, 5 * kMs));  // Arrives at t=10ms.

  queue.Push(11 * kMs, EventPriority::kMarketTick,
             MakeTick(11 * kMs, kPrice, 100));

  std::vector<OrderStatus> update_statuses;
  int fill_count = 0;
  while (auto event = queue.Pop()) {
    if (auto* req = std::get_if<OrderRequest>(&event->payload)) {
      sim.ProcessOrderArrival(*req, event->ts_ns);
    } else if (auto* cancel = std::get_if<CancelRequest>(&event->payload)) {
      EXPECT_EQ(event->ts_ns, 10 * kMs);
      sim.ProcessCancelArrival(*cancel, event->ts_ns);
    } else if (auto* tick = std::get_if<TradeTickEvent>(&event->payload)) {
      EXPECT_EQ(tick->ts_ns, 11 * kMs);
      EXPECT_EQ(sim.OnTradeTick(*tick), 0U);
    } else if (std::holds_alternative<FillEvent>(event->payload)) {
      ++fill_count;
    } else if (auto* update = std::get_if<OrderUpdateEvent>(&event->payload)) {
      update_statuses.push_back(update->status);
    }
  }

  EXPECT_EQ(fill_count, 0);
  EXPECT_EQ(update_statuses,
            (std::vector<OrderStatus>{OrderStatus::kNew,
                                      OrderStatus::kCancelled}));
  const SimOrder* order = sim.FindOrder(id);
  ASSERT_NE(order, nullptr);
  EXPECT_EQ(order->status, OrderStatus::kCancelled);
  EXPECT_EQ(order->cum_qty, 0);
  EXPECT_EQ(order->leaves_qty, 0);
}

TEST(MatchingSimulatorTest, PartialFillThenCancelKeepsFilledQty) {
  constexpr TimestampNs kOrderLatency = 5 * kMs;
  constexpr TimestampNs kReportLatency = 2 * kMs;
  EventQueue queue;
  MatchingSimulator sim(queue,
                        LatencyModel(LatencyConfig{kOrderLatency,
                                                   kReportLatency}));

  const trading::OrderId id = sim.SubmitOrder(
      MakeLimitOrder(trading::Side::kBuy, kPrice, 200), 0);
  ASSERT_TRUE(sim.SubmitCancel(id, 5 * kMs));  // Arrives at t=10ms.

  queue.Push(6 * kMs, EventPriority::kMarketTick,
             MakeTick(6 * kMs, kPrice, 80));

  std::vector<FillEvent> fills;
  std::vector<Step> updates;
  while (auto event = queue.Pop()) {
    if (auto* req = std::get_if<OrderRequest>(&event->payload)) {
      sim.ProcessOrderArrival(*req, event->ts_ns);
    } else if (auto* cancel = std::get_if<CancelRequest>(&event->payload)) {
      EXPECT_EQ(event->ts_ns, 10 * kMs);
      sim.ProcessCancelArrival(*cancel, event->ts_ns);
    } else if (auto* tick = std::get_if<TradeTickEvent>(&event->payload)) {
      EXPECT_EQ(sim.OnTradeTick(*tick), 1U);
    } else if (auto* fill = std::get_if<FillEvent>(&event->payload)) {
      fills.push_back(*fill);
    } else if (auto* update = std::get_if<OrderUpdateEvent>(&event->payload)) {
      updates.push_back(MakeStep(event->ts_ns, EventPriority::kReportDeliver,
                                 StepKind::kOrderUpdate, update->status,
                                 update->reject_reason, update->cum_qty,
                                 update->leaves_qty));
    } else {
      FAIL() << "unexpected event payload";
    }
  }

  ASSERT_EQ(fills.size(), 1U);
  EXPECT_EQ(fills[0].fill_qty, 80);
  EXPECT_EQ(fills[0].fill_price, kPrice);
  EXPECT_EQ(fills[0].ts_ns, 6 * kMs + kReportLatency);

  const std::vector<Step> expected{
      MakeStep(5 * kMs + kReportLatency, EventPriority::kReportDeliver,
               StepKind::kOrderUpdate, OrderStatus::kNew, RejectReason::kNone,
               0, 200),
      MakeStep(6 * kMs + kReportLatency, EventPriority::kReportDeliver,
               StepKind::kOrderUpdate, OrderStatus::kPartiallyFilled,
               RejectReason::kNone, 80, 120),
      MakeStep(10 * kMs + kReportLatency, EventPriority::kReportDeliver,
               StepKind::kOrderUpdate, OrderStatus::kCancelled,
               RejectReason::kNone, 80, 0),
  };
  EXPECT_EQ(updates, expected);

  const SimOrder* order = sim.FindOrder(id);
  ASSERT_NE(order, nullptr);
  EXPECT_EQ(order->status, OrderStatus::kCancelled);
  EXPECT_EQ(order->cum_qty, 80);
  EXPECT_EQ(order->leaves_qty, 0);
}

TEST(MatchingSimulatorTest, SubmitOrderOverwritesClientIdAndSubmitTs) {
  constexpr TimestampNs kOrderLatency = 5 * kMs;
  EventQueue queue;
  MatchingSimulator sim(queue,
                        LatencyModel(LatencyConfig{kOrderLatency, 0}));

  OrderRequest req = MakeLimitOrder(trading::Side::kBuy, kPrice, 100);
  req.client_order_id = 999;
  req.submit_ts_ns = 123'456;
  const trading::OrderId first_id = sim.SubmitOrder(req, 42);
  EXPECT_EQ(first_id, 1U);
  EXPECT_EQ(sim.NextOrderId(), 2U);

  auto event = queue.Pop();
  ASSERT_TRUE(event.has_value());
  EXPECT_EQ(event->ts_ns, 5 * kMs + 42);
  EXPECT_EQ(event->priority, EventPriority::kOrderArrive);
  auto* arrived = std::get_if<OrderRequest>(&event->payload);
  ASSERT_NE(arrived, nullptr);
  EXPECT_EQ(arrived->client_order_id, 1U);
  EXPECT_EQ(arrived->submit_ts_ns, 42U);

  OrderRequest second_req = MakeLimitOrder(trading::Side::kSell, kPrice, 50);
  second_req.client_order_id = 1;  // Stale caller ID must be overwritten.
  second_req.submit_ts_ns = 0;
  const trading::OrderId second_id = sim.SubmitOrder(second_req, 100);
  EXPECT_EQ(second_id, 2U);
  EXPECT_EQ(sim.NextOrderId(), 3U);

  auto second_event = queue.Pop();
  ASSERT_TRUE(second_event.has_value());
  EXPECT_EQ(second_event->ts_ns, 5 * kMs + 100);
  auto* second_arrived = std::get_if<OrderRequest>(&second_event->payload);
  ASSERT_NE(second_arrived, nullptr);
  EXPECT_EQ(second_arrived->client_order_id, 2U);
  EXPECT_EQ(second_arrived->submit_ts_ns, 100U);
  EXPECT_TRUE(queue.Empty());
}

TEST(MatchingSimulatorTest, SubmitCancelUnknownOrderUsesZeroSymbol) {
  constexpr TimestampNs kOrderLatency = 5 * kMs;
  constexpr TimestampNs kReportLatency = 2 * kMs;
  EventQueue queue;
  MatchingSimulator sim(queue,
                        LatencyModel(LatencyConfig{kOrderLatency,
                                                   kReportLatency}));

  EXPECT_TRUE(sim.SubmitCancel(999, 10));
  auto event = queue.Pop();
  ASSERT_TRUE(event.has_value());
  EXPECT_EQ(event->ts_ns, 5 * kMs + 10);
  EXPECT_EQ(event->priority, EventPriority::kCancelArrive);
  auto* cancel = std::get_if<CancelRequest>(&event->payload);
  ASSERT_NE(cancel, nullptr);
  EXPECT_EQ(cancel->client_order_id, 999U);
  EXPECT_EQ(cancel->symbol, 0U);
  EXPECT_EQ(cancel->submit_ts_ns, 10U);

  sim.ProcessCancelArrival(*cancel, event->ts_ns);
  auto report = queue.Pop();
  ASSERT_TRUE(report.has_value());
  EXPECT_EQ(report->ts_ns, 5 * kMs + 10 + kReportLatency);
  EXPECT_EQ(report->priority, EventPriority::kReportDeliver);
  auto* update = std::get_if<OrderUpdateEvent>(&report->payload);
  ASSERT_NE(update, nullptr);
  EXPECT_EQ(update->client_order_id, 999U);
  EXPECT_EQ(update->status, OrderStatus::kRejected);
  EXPECT_EQ(update->reject_reason, RejectReason::kOrderNotFound);
  EXPECT_EQ(update->cum_qty, 0);
  EXPECT_EQ(update->leaves_qty, 0);
  EXPECT_EQ(update->ts_ns, report->ts_ns);
}

TEST(MatchingSimulatorTest, InvalidOrdersRejectedAfterReportLatency) {
  constexpr TimestampNs kOrderLatency = 5 * kMs;
  constexpr TimestampNs kReportLatency = 2 * kMs;
  EventQueue queue;
  MatchingSimulator sim(queue,
                        LatencyModel(LatencyConfig{kOrderLatency,
                                                   kReportLatency}));

  const trading::OrderId zero_qty_id = sim.SubmitOrder(
      MakeLimitOrder(trading::Side::kBuy, kPrice, 0), 0);
  EXPECT_EQ(zero_qty_id, 1U);
  auto arrive_event = queue.Pop();
  ASSERT_TRUE(arrive_event.has_value());
  EXPECT_EQ(arrive_event->ts_ns, 5 * kMs);
  EXPECT_EQ(arrive_event->priority, EventPriority::kOrderArrive);
  auto* req = std::get_if<OrderRequest>(&arrive_event->payload);
  ASSERT_NE(req, nullptr);
  sim.ProcessOrderArrival(*req, arrive_event->ts_ns);

  auto report = queue.Pop();
  ASSERT_TRUE(report.has_value());
  EXPECT_EQ(report->ts_ns, 5 * kMs + kReportLatency);
  EXPECT_EQ(report->priority, EventPriority::kReportDeliver);
  auto* update = std::get_if<OrderUpdateEvent>(&report->payload);
  ASSERT_NE(update, nullptr);
  EXPECT_EQ(update->client_order_id, zero_qty_id);
  EXPECT_EQ(update->status, OrderStatus::kRejected);
  EXPECT_EQ(update->reject_reason, RejectReason::kInvalidOrder);
  EXPECT_EQ(update->leaves_qty, 0);
  EXPECT_EQ(update->cum_qty, 0);
  EXPECT_EQ(update->ts_ns, report->ts_ns);
  EXPECT_TRUE(queue.Empty());

  const SimOrder* rejected_order = sim.FindOrder(zero_qty_id);
  ASSERT_NE(rejected_order, nullptr);
  EXPECT_EQ(rejected_order->status, OrderStatus::kRejected);
  EXPECT_EQ(rejected_order->reject_reason, RejectReason::kInvalidOrder);
  EXPECT_EQ(rejected_order->cum_qty, 0);
  EXPECT_EQ(rejected_order->leaves_qty, 0);

  // Limit order with non-positive price is also rejected.
  const trading::OrderId zero_price_id = sim.SubmitOrder(
      MakeLimitOrder(trading::Side::kBuy, 0, 100), 10 * kMs);
  EXPECT_EQ(zero_price_id, 2U);
  auto price_arrive = queue.Pop();
  ASSERT_TRUE(price_arrive.has_value());
  EXPECT_EQ(price_arrive->ts_ns, 15 * kMs);
  auto* price_req = std::get_if<OrderRequest>(&price_arrive->payload);
  ASSERT_NE(price_req, nullptr);
  sim.ProcessOrderArrival(*price_req, price_arrive->ts_ns);

  auto price_report = queue.Pop();
  ASSERT_TRUE(price_report.has_value());
  EXPECT_EQ(price_report->ts_ns, 15 * kMs + kReportLatency);
  auto* price_update = std::get_if<OrderUpdateEvent>(&price_report->payload);
  ASSERT_NE(price_update, nullptr);
  EXPECT_EQ(price_update->status, OrderStatus::kRejected);
  EXPECT_EQ(price_update->reject_reason, RejectReason::kInvalidOrder);
  EXPECT_EQ(price_update->leaves_qty, 0);
  EXPECT_TRUE(queue.Empty());
}

TEST(MatchingSimulatorTest, UnsupportedOrderTypesRejected) {
  constexpr TimestampNs kReportLatency = 2 * kMs;
  EventQueue queue;
  MatchingSimulator sim(queue, LatencyModel(LatencyConfig{0, kReportLatency}));

  const trading::OrderType unsupported_types[] = {
      trading::OrderType::kIOC,
      trading::OrderType::kFOK,
      static_cast<trading::OrderType>(42),
  };
  for (const trading::OrderType type : unsupported_types) {
    OrderRequest req = MakeLimitOrder(trading::Side::kBuy, kPrice, 100);
    req.order_type = type;
    const trading::OrderId id = sim.SubmitOrder(req, 0);

    auto arrive_event = queue.Pop();
    ASSERT_TRUE(arrive_event.has_value());
    auto* arrived = std::get_if<OrderRequest>(&arrive_event->payload);
    ASSERT_NE(arrived, nullptr);
    sim.ProcessOrderArrival(*arrived, arrive_event->ts_ns);

    auto report = queue.Pop();
    ASSERT_TRUE(report.has_value());
    EXPECT_EQ(report->ts_ns, kReportLatency);
    auto* update = std::get_if<OrderUpdateEvent>(&report->payload);
    ASSERT_NE(update, nullptr);
    EXPECT_EQ(update->client_order_id, id);
    EXPECT_EQ(update->status, OrderStatus::kRejected);
    EXPECT_EQ(update->reject_reason, RejectReason::kInvalidOrder);
    EXPECT_EQ(update->leaves_qty, 0);
    EXPECT_EQ(update->cum_qty, 0);

    const SimOrder* order = sim.FindOrder(id);
    ASSERT_NE(order, nullptr);
    EXPECT_EQ(order->status, OrderStatus::kRejected);
    EXPECT_EQ(order->reject_reason, RejectReason::kInvalidOrder);
    EXPECT_EQ(order->leaves_qty, 0);
    EXPECT_EQ(order->cum_qty, 0);
    EXPECT_TRUE(queue.Empty());
  }
}

TEST(MatchingSimulatorTest, SameTimestampCancelBeatsItsOwnOrder) {
  for (const TimestampNs order_latency : {TimestampNs{0}, 5 * kMs}) {
    constexpr TimestampNs kReportLatency = 2 * kMs;
    const TimestampNs submit_ts = 0;
    const TimestampNs arrival_ts = submit_ts + order_latency;
    EventQueue queue;
    MatchingSimulator sim(
        queue, LatencyModel(LatencyConfig{order_latency, kReportLatency}));

    const trading::OrderId id = sim.SubmitOrder(
        MakeLimitOrder(trading::Side::kBuy, kPrice, 100), submit_ts);
    ASSERT_TRUE(sim.SubmitCancel(id, submit_ts));

    // Ticks at and after arrival must never fill the cancelled order.
    queue.Push(arrival_ts, EventPriority::kMarketTick,
               MakeTick(arrival_ts, kPrice, 100));
    queue.Push(arrival_ts + kMs, EventPriority::kMarketTick,
               MakeTick(arrival_ts + kMs, kPrice, 100));

    std::vector<OrderUpdateEvent> updates;
    std::vector<FillEvent> fills;
    std::size_t fill_count = 0;
    while (auto event = queue.Pop()) {
      if (auto* req = std::get_if<OrderRequest>(&event->payload)) {
        sim.ProcessOrderArrival(*req, event->ts_ns);
      } else if (auto* cancel = std::get_if<CancelRequest>(&event->payload)) {
        sim.ProcessCancelArrival(*cancel, event->ts_ns);
      } else if (auto* tick = std::get_if<TradeTickEvent>(&event->payload)) {
        fill_count += sim.OnTradeTick(*tick);
      } else if (auto* fill = std::get_if<FillEvent>(&event->payload)) {
        fills.push_back(*fill);
      } else if (auto* update = std::get_if<OrderUpdateEvent>(&event->payload)) {
        updates.push_back(*update);
      } else {
        FAIL() << "unexpected event payload";
      }
    }

    EXPECT_EQ(fill_count, 0U);
    EXPECT_TRUE(fills.empty());
    ASSERT_EQ(updates.size(), 1U);
    EXPECT_EQ(updates[0].client_order_id, id);
    EXPECT_EQ(updates[0].status, OrderStatus::kCancelled);
    EXPECT_EQ(updates[0].reject_reason, RejectReason::kNone);
    EXPECT_EQ(updates[0].leaves_qty, 0);
    EXPECT_EQ(updates[0].cum_qty, 0);
    EXPECT_EQ(updates[0].ts_ns, arrival_ts + kReportLatency);

    const SimOrder* order = sim.FindOrder(id);
    ASSERT_NE(order, nullptr);
    EXPECT_EQ(order->status, OrderStatus::kCancelled);
    EXPECT_EQ(order->leaves_qty, 0);
    EXPECT_EQ(order->cum_qty, 0);
    EXPECT_EQ(order->arrival_ts_ns, arrival_ts);
  }
}

}  // namespace
