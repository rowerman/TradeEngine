#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "algo/algo_engine.h"
#include "algo/executors/iceberg_executor.h"
#include "algo/executors/pov_executor.h"
#include "algo/executors/twap_executor.h"
#include "gateway/protocol/order_wire.h"

namespace {

using algo::AlgoEngine;
using algo::AlgoType;
using algo::CancelChildRequest;
using algo::ChildOrderId;
using algo::ChildOrderRequest;
using algo::ChildState;
using algo::ExecutionReport;
using algo::IClock;
using algo::IMarketDataView;
using algo::IOrderSender;
using algo::MarketSnapshot;
using algo::OrderId;
using algo::OrderType;
using algo::ParentOrder;
using algo::ParentOrderId;
using algo::ParentOrderParams;
using algo::ParentState;
using algo::ParentSubmitRequest;
using algo::Price;
using algo::Qty;
using algo::ReportKind;
using algo::ReportOutcome;
using algo::ReportResult;
using algo::Side;
using algo::SubmitStatus;
using algo::SymbolId;
using algo::TimestampMs;
using algo::TradeId;
using algo::kPriceTick;
namespace wire = gateway::wire;

constexpr Price kLimitPrice = 10'000;
constexpr Qty kLotSize = 100;
constexpr SymbolId kSymbolId = 600'000;
constexpr algo::AccountId kAccountId = 42;

std::uint64_t MsToNs(TimestampMs ts_ms) {
  return ts_ms <= 0 ? 0U : static_cast<std::uint64_t>(ts_ms) * 1'000'000ULL;
}

TimestampMs NsToMs(std::uint64_t ts_ns) {
  return static_cast<TimestampMs>(ts_ns / 1'000'000ULL);
}

std::array<char, wire::kClientOrderIdBytes> ClientOrderIdFor(
    ChildOrderId child_id) {
  std::array<char, wire::kClientOrderIdBytes> out{};
  const std::string text = "algo-" + std::to_string(child_id);
  const std::size_t count = std::min(out.size(), text.size());
  for (std::size_t i = 0; i < count; ++i) {
    out[i] = text[i];
  }
  return out;
}

void AppendBytes(std::vector<std::byte>& dst,
                 std::span<const std::byte> src) {
  dst.insert(dst.end(), src.begin(), src.end());
}

// In-memory bidirectional byte channel. Both sides communicate exclusively
// through real gateway::protocol wire frames.
struct LoopbackTransport {
  std::vector<std::byte> client_to_server;
  std::vector<std::byte> server_to_client;
  bool connected{true};
};

class GatewayAdapterState {
 public:
  void OnNewOrderSent(const ChildOrderRequest& req) {
    ChildAdapterState state;
    state.orig_qty = req.qty;
    children_[req.child_id] = state;
  }

  std::optional<ExecutionReport> Translate(
      const wire::ExecReportMessage& msg) {
    const auto it = children_.find(msg.request_id);
    if (it == children_.end()) {
      ++unknown_child_frames_;
      return std::nullopt;
    }
    ChildAdapterState& child = it->second;
    BackfillExchangeOrderId(child, msg.order_id);

    ExecutionReport report;
    report.child_id = msg.request_id;
    report.exchange_order_id =
        msg.order_id != 0 ? msg.order_id : child.exchange_order_id;
    report.report_ts_ms = NsToMs(msg.timestamp_ns);
    report.reject_reason = 0;

    switch (msg.exec_type) {
      case wire::ExecType::kAck:
        report.kind = ReportKind::kAck;
        report.leaves_qty = RemainingLeaves(child);
        ++exec_reports_translated_;
        return report;
      case wire::ExecType::kFill: {
        const bool valid_fill =
            msg.trade_id != 0 && msg.exec_qty > 0 &&
            msg.exec_qty <= RemainingLeaves(child);
        if (valid_fill) {
          const auto key = std::make_pair(msg.request_id, msg.trade_id);
          if (!seen_fills_.insert(key).second) {
            ++duplicate_fills_suppressed_;
            return std::nullopt;
          }
          child.filled_qty += msg.exec_qty;
        }
        // The wire carries no cum_qty; cross-check the wire leaves_qty against
        // locally tracker quantities for observability, but always forward the
        // wire value so AlgoEngine performs its authoritative reconciliation.
        const Qty inferred_leaves = RemainingLeaves(child);
        if (msg.leaves_qty != inferred_leaves) {
          ++wire_leaves_mismatches_;
        }
        report.kind = ReportKind::kFill;
        report.trade_id = msg.trade_id;
        report.exec_price =
            msg.exec_price != 0 ? msg.exec_price : msg.price;
        report.exec_qty = msg.exec_qty;
        report.leaves_qty = msg.leaves_qty;
        ++exec_reports_translated_;
        return report;
      }
      case wire::ExecType::kCanceled:
        report.kind = ReportKind::kCanceled;
        report.leaves_qty = 0;
        ++exec_reports_translated_;
        return report;
    }
    return std::nullopt;
  }

  std::optional<ExecutionReport> Translate(const wire::RejectMessage& msg) {
    const auto it = children_.find(msg.request_id);
    if (it == children_.end()) {
      ++unknown_child_frames_;
      return std::nullopt;
    }
    ChildAdapterState& child = it->second;
    BackfillExchangeOrderId(child, msg.order_id);

    ExecutionReport report;
    report.child_id = msg.request_id;
    report.exchange_order_id =
        msg.order_id != 0 ? msg.order_id : child.exchange_order_id;
    report.report_ts_ms = NsToMs(msg.timestamp_ns);
    report.reject_reason = static_cast<std::uint32_t>(msg.reason);
    report.leaves_qty = RemainingLeaves(child);
    report.kind = msg.cmd_type == trading::CmdType::kCancelOrder
                      ? ReportKind::kCancelReject
                      : ReportKind::kNewReject;
    ++rejects_translated_;
    return report;
  }

  std::size_t order_id_backfills() const noexcept {
    return order_id_backfills_;
  }
  std::size_t duplicate_fills_suppressed() const noexcept {
    return duplicate_fills_suppressed_;
  }
  std::size_t wire_leaves_mismatches() const noexcept {
    return wire_leaves_mismatches_;
  }
  std::size_t exec_reports_translated() const noexcept {
    return exec_reports_translated_;
  }
  std::size_t rejects_translated() const noexcept {
    return rejects_translated_;
  }
  std::size_t unknown_child_frames() const noexcept {
    return unknown_child_frames_;
  }

 private:
  struct ChildAdapterState {
    Qty orig_qty{0};
    Qty filled_qty{0};
    OrderId exchange_order_id{0};
  };

  static Qty RemainingLeaves(const ChildAdapterState& child) {
    return child.orig_qty - child.filled_qty;
  }

  void BackfillExchangeOrderId(ChildAdapterState& child, OrderId order_id) {
    if (child.exchange_order_id == 0 && order_id != 0) {
      child.exchange_order_id = order_id;
      ++order_id_backfills_;
    }
  }

  std::map<ChildOrderId, ChildAdapterState> children_;
  std::set<std::pair<ChildOrderId, TradeId>> seen_fills_;
  std::size_t order_id_backfills_{0};
  std::size_t duplicate_fills_suppressed_{0};
  std::size_t wire_leaves_mismatches_{0};
  std::size_t exec_reports_translated_{0};
  std::size_t rejects_translated_{0};
  std::size_t unknown_child_frames_{0};
};

class GatewayOrderSender : public IOrderSender {
 public:
  GatewayOrderSender(LoopbackTransport& transport, GatewayAdapterState& state)
      : transport_(transport), state_(state) {}

  bool SendNewOrder(const ChildOrderRequest& req) override {
    if (!transport_.connected) {
      return false;
    }
    wire::NewOrderMessage msg;
    msg.request_id = req.child_id;
    msg.account_id = req.account_id;
    msg.timestamp_ns = MsToNs(req.submit_ts_ms);
    msg.price = req.price;
    msg.qty = req.qty;
    msg.client_order_id = ClientOrderIdFor(req.child_id);
    msg.symbol_id = req.symbol_id;
    msg.side = req.side;
    msg.order_type = req.order_type;

    const wire::EncodeResult encoded =
        wire::EncodeOrderMessage(msg, next_sequence_);
    if (!encoded.ok()) {
      ++encode_failures_;
      return false;
    }
    ++next_sequence_;
    AppendBytes(transport_.client_to_server, encoded.frame.view());
    state_.OnNewOrderSent(req);
    last_new_order_ = msg;
    ++new_orders_sent_;
    return true;
  }

  bool SendCancelOrder(const CancelChildRequest& req) override {
    if (!transport_.connected) {
      return false;
    }
    wire::CancelOrderMessage msg;
    msg.request_id = req.child_id;
    msg.order_id = req.exchange_order_id;
    msg.timestamp_ns = MsToNs(req.request_ts_ms);
    msg.symbol_id = req.symbol_id;

    const wire::EncodeResult encoded =
        wire::EncodeOrderMessage(msg, next_sequence_);
    if (!encoded.ok()) {
      ++encode_failures_;
      return false;
    }
    ++next_sequence_;
    AppendBytes(transport_.client_to_server, encoded.frame.view());
    last_cancel_order_ = msg;
    ++cancel_orders_sent_;
    return true;
  }

  bool IsConnected() const noexcept override { return transport_.connected; }

  std::size_t new_orders_sent() const noexcept { return new_orders_sent_; }
  std::size_t cancel_orders_sent() const noexcept {
    return cancel_orders_sent_;
  }
  std::size_t encode_failures() const noexcept { return encode_failures_; }
  const std::optional<wire::NewOrderMessage>& last_new_order() const noexcept {
    return last_new_order_;
  }
  const std::optional<wire::CancelOrderMessage>& last_cancel_order()
      const noexcept {
    return last_cancel_order_;
  }

 private:
  LoopbackTransport& transport_;
  GatewayAdapterState& state_;
  std::uint64_t next_sequence_{1};
  std::size_t new_orders_sent_{0};
  std::size_t cancel_orders_sent_{0};
  std::size_t encode_failures_{0};
  std::optional<wire::NewOrderMessage> last_new_order_;
  std::optional<wire::CancelOrderMessage> last_cancel_order_;
};

class MockGatewayServer {
 public:
  struct ServerOrder {
    ChildOrderId child_id{0};
    OrderId order_id{0};
    algo::AccountId account_id{0};
    SymbolId symbol_id{0};
    Side side{Side::kBuy};
    OrderType order_type{OrderType::kLimit};
    Price price{0};
    Qty orig_qty{0};
    Qty filled_qty{0};
  };

  explicit MockGatewayServer(LoopbackTransport& transport)
      : transport_(transport) {}

  bool auto_ack_new{true};
  bool auto_cancel{true};
  bool reject_new_orders{false};
  bool reject_cancel_orders{false};
  trading::RejectReason new_reject_reason{
      trading::RejectReason::kInvalidOrder};
  trading::RejectReason cancel_reject_reason{
      trading::RejectReason::kInvalidOrder};

  bool ProcessInbound() {
    std::span<const std::byte> input(transport_.client_to_server);
    std::size_t consumed_total = 0;
    while (!input.empty()) {
      const wire::OrderFrameDecodeResult decoded =
          wire::DecodeNextOrderFrame(input);
      if (decoded.status == wire::CodecStatus::kNeedMoreData) {
        break;
      }
      if (!decoded.ok()) {
        last_decode_status_ = decoded.status;
        return false;
      }
      input = input.subspan(decoded.consumed);
      consumed_total += decoded.consumed;
      received_.push_back(decoded.frame.message);
      if (!HandleMessage(decoded.frame.message)) {
        return false;
      }
    }
    transport_.client_to_server.erase(
        transport_.client_to_server.begin(),
        transport_.client_to_server.begin() +
            static_cast<std::ptrdiff_t>(consumed_total));
    return true;
  }

  bool SendAck(ChildOrderId child_id) {
    const auto it = orders_.find(child_id);
    if (it == orders_.end()) {
      return false;
    }
    ServerOrder& order = it->second;
    wire::ExecReportMessage msg =
        BaseExecReport(order, wire::ExecType::kAck);
    msg.leaves_qty = order.orig_qty - order.filled_qty;
    return SendMessage(msg);
  }

  bool SendFill(ChildOrderId child_id, Qty exec_qty, TradeId trade_id,
                Qty leaves_qty, Price exec_price = 0) {
    const auto it = orders_.find(child_id);
    if (it == orders_.end()) {
      return false;
    }
    ServerOrder& order = it->second;
    wire::ExecReportMessage msg =
        BaseExecReport(order, wire::ExecType::kFill);
    msg.trade_id = trade_id;
    msg.exec_qty = exec_qty;
    msg.exec_price = exec_price != 0 ? exec_price : order.price;
    msg.leaves_qty = leaves_qty;
    order.filled_qty += exec_qty;
    last_exec_report_ = msg;
    return SendMessage(msg);
  }

  bool ResendLastExecReport() {
    if (!last_exec_report_.has_value()) {
      return false;
    }
    return SendMessage(*last_exec_report_);
  }

  bool SendCanceled(ChildOrderId child_id, std::uint64_t timestamp_ns = 0) {
    const auto it = orders_.find(child_id);
    if (it == orders_.end()) {
      return false;
    }
    ServerOrder& order = it->second;
    wire::ExecReportMessage msg =
        BaseExecReport(order, wire::ExecType::kCanceled);
    if (timestamp_ns != 0) {
      msg.timestamp_ns = timestamp_ns;
    }
    msg.leaves_qty = 0;
    return SendMessage(msg);
  }

  bool SendMessage(const wire::OrderMessage& message) {
    const wire::EncodeResult encoded =
        wire::EncodeOrderMessage(message, next_sequence_);
    if (!encoded.ok()) {
      last_encode_status_ = encoded.status;
      return false;
    }
    ++next_sequence_;
    AppendBytes(transport_.server_to_client, encoded.frame.view());
    ++frames_sent_;
    return true;
  }

  const ServerOrder* FindOrder(ChildOrderId child_id) const noexcept {
    const auto it = orders_.find(child_id);
    return it == orders_.end() ? nullptr : &it->second;
  }
  const std::vector<wire::OrderMessage>& received() const noexcept {
    return received_;
  }
  std::size_t frames_sent() const noexcept { return frames_sent_; }
  wire::CodecStatus last_decode_status() const noexcept {
    return last_decode_status_;
  }
  wire::CodecStatus last_encode_status() const noexcept {
    return last_encode_status_;
  }

 private:
  bool HandleMessage(const wire::OrderMessage& message) {
    if (const auto* new_order =
            std::get_if<wire::NewOrderMessage>(&message)) {
      return HandleNewOrder(*new_order);
    }
    if (const auto* cancel =
            std::get_if<wire::CancelOrderMessage>(&message)) {
      return HandleCancelOrder(*cancel);
    }
    ++unexpected_messages_;
    return true;
  }

  bool HandleNewOrder(const wire::NewOrderMessage& msg) {
    ServerOrder order;
    order.child_id = msg.request_id;
    order.account_id = msg.account_id;
    order.symbol_id = msg.symbol_id;
    order.side = msg.side;
    order.order_type = msg.order_type;
    order.price = msg.price;
    order.orig_qty = msg.qty;

    if (reject_new_orders) {
      orders_[order.child_id] = order;
      return SendReject(msg.request_id, 0, msg.price, msg.qty,
                        msg.symbol_id, msg.side, trading::CmdType::kNewOrder,
                        new_reject_reason, msg.timestamp_ns);
    }

    order.order_id = next_order_id_++;
    orders_[order.child_id] = order;
    exchange_to_child_[order.order_id] = order.child_id;
    if (auto_ack_new) {
      return SendAck(order.child_id);
    }
    return true;
  }

  bool HandleCancelOrder(const wire::CancelOrderMessage& msg) {
    const auto it = orders_.find(msg.request_id);
    if (it == orders_.end()) {
      return SendReject(msg.request_id, msg.order_id, 0, 0, msg.symbol_id,
                        Side::kBuy, trading::CmdType::kCancelOrder,
                        trading::RejectReason::kInvalidOrder,
                        msg.timestamp_ns);
    }
    const ServerOrder& order = it->second;
    if (order.order_id == 0 || msg.order_id != order.order_id) {
      return SendReject(msg.request_id, msg.order_id, order.price,
                        order.orig_qty, order.symbol_id, order.side,
                        trading::CmdType::kCancelOrder,
                        trading::RejectReason::kInvalidOrder,
                        msg.timestamp_ns);
    }
    if (reject_cancel_orders) {
      return SendReject(msg.request_id, msg.order_id, order.price,
                        order.orig_qty, order.symbol_id, order.side,
                        trading::CmdType::kCancelOrder,
                        cancel_reject_reason, msg.timestamp_ns);
    }
    if (auto_cancel) {
      return SendCanceled(order.child_id, msg.timestamp_ns);
    }
    return true;
  }

  wire::ExecReportMessage BaseExecReport(const ServerOrder& order,
                                         wire::ExecType exec_type) {
    wire::ExecReportMessage msg;
    msg.order_id = order.order_id;
    msg.request_id = order.child_id;
    msg.timestamp_ns = NextTimestampNs();
    msg.account_id = order.account_id;
    msg.price = order.price;
    msg.qty = order.orig_qty;
    msg.symbol_id = order.symbol_id;
    msg.side = order.side;
    msg.order_type = order.order_type;
    msg.exec_type = exec_type;
    return msg;
  }

  bool SendReject(ChildOrderId child_id, OrderId order_id, Price price,
                  Qty qty, SymbolId symbol_id, Side side,
                  trading::CmdType cmd_type, trading::RejectReason reason,
                  std::uint64_t timestamp_ns = 0) {
    wire::RejectMessage msg;
    msg.request_id = child_id;
    msg.order_id = order_id;
    msg.timestamp_ns =
        timestamp_ns != 0 ? timestamp_ns : NextTimestampNs();
    msg.price = price;
    msg.qty = qty;
    msg.symbol_id = symbol_id;
    msg.side = side;
    msg.cmd_type = cmd_type;
    msg.reason = reason;
    return SendMessage(msg);
  }

  std::uint64_t NextTimestampNs() {
    const TimestampMs ts_ms = next_timestamp_ms_;
    ++next_timestamp_ms_;
    return MsToNs(ts_ms);
  }

  LoopbackTransport& transport_;
  std::uint64_t next_sequence_{1};
  TimestampMs next_timestamp_ms_{1'000};
  OrderId next_order_id_{100'000};
  std::vector<wire::OrderMessage> received_;
  std::map<ChildOrderId, ServerOrder> orders_;
  std::map<OrderId, ChildOrderId> exchange_to_child_;
  std::optional<wire::ExecReportMessage> last_exec_report_;
  std::size_t frames_sent_{0};
  std::size_t unexpected_messages_{0};
  wire::CodecStatus last_decode_status_{wire::CodecStatus::kOk};
  wire::CodecStatus last_encode_status_{wire::CodecStatus::kOk};
};

class GatewayClientAdapter {
 public:
  GatewayClientAdapter(LoopbackTransport& transport,
                       GatewayAdapterState& state)
      : transport_(transport), state_(state) {}

  std::vector<ReportResult> Pump(AlgoEngine& engine) {
    std::vector<ReportResult> results;
    std::span<const std::byte> input(transport_.server_to_client);
    std::size_t consumed_total = 0;
    while (!input.empty()) {
      const wire::OrderFrameDecodeResult decoded =
          wire::DecodeNextOrderFrame(input);
      if (decoded.status == wire::CodecStatus::kNeedMoreData) {
        break;
      }
      if (!decoded.ok()) {
        last_decode_status_ = decoded.status;
        ++decode_errors_;
        break;
      }
      input = input.subspan(decoded.consumed);
      consumed_total += decoded.consumed;

      std::optional<ExecutionReport> report;
      if (const auto* exec =
              std::get_if<wire::ExecReportMessage>(&decoded.frame.message)) {
        report = state_.Translate(*exec);
      } else if (const auto* reject =
                     std::get_if<wire::RejectMessage>(
                         &decoded.frame.message)) {
        report = state_.Translate(*reject);
      } else {
        ++unexpected_frames_;
        continue;
      }
      if (!report.has_value()) {
        continue;
      }
      results.push_back(engine.OnOrderReport(*report));
    }
    transport_.server_to_client.erase(
        transport_.server_to_client.begin(),
        transport_.server_to_client.begin() +
            static_cast<std::ptrdiff_t>(consumed_total));
    return results;
  }

  std::size_t decode_errors() const noexcept { return decode_errors_; }
  std::size_t unexpected_frames() const noexcept {
    return unexpected_frames_;
  }
  wire::CodecStatus last_decode_status() const noexcept {
    return last_decode_status_;
  }

 private:
  LoopbackTransport& transport_;
  GatewayAdapterState& state_;
  std::size_t decode_errors_{0};
  std::size_t unexpected_frames_{0};
  wire::CodecStatus last_decode_status_{wire::CodecStatus::kOk};
};

class MockMarketData : public IMarketDataView {
 public:
  MockMarketData() {
    snapshot.best_bid = 9'900;
    snapshot.best_ask = 10'100;
    snapshot.bid_qty = 2'000;
    snapshot.ask_qty = 2'000;
    snapshot.reference_price = kLimitPrice;
    snapshot.limit_up_price = 12'000;
    snapshot.limit_down_price = 8'000;
    snapshot.valid = true;
  }

  bool GetSnapshot(SymbolId, MarketSnapshot& out) const noexcept override {
    out = snapshot;
    return true;
  }

  void RecordOwnFill(SymbolId, Qty fill_qty) noexcept override {
    ++own_fill_calls;
    own_fill_qty += fill_qty;
  }

  MarketSnapshot snapshot;
  std::size_t own_fill_calls{0};
  Qty own_fill_qty{0};
};

class MockClock : public IClock {
 public:
  TimestampMs NowMs() const noexcept override { return now_ms; }

  TimestampMs now_ms{0};
};

ParentSubmitRequest MakeParentRequest(ParentOrderId id, AlgoType algo_type,
                                      Qty total_qty,
                                      double participation_rate = 0.0) {
  ParentSubmitRequest req;
  req.parent_id = id;
  req.symbol_id = kSymbolId;
  req.account_id = kAccountId;
  req.algo_type = algo_type;
  req.side = Side::kBuy;
  req.total_qty = total_qty;
  req.lot_size = kLotSize;
  req.limit_price = 0;
  req.tick_size = kPriceTick;
  req.participation_rate = participation_rate;
  req.start_ts_ms = 0;
  req.end_ts_ms = 60'000;
  return req;
}

ParentOrderParams ParamsFromParent(const ParentOrder& parent) {
  ParentOrderParams params;
  params.parent_id = parent.parent_id;
  params.symbol_id = parent.symbol_id;
  params.account_id = parent.account_id;
  params.algo_type = parent.algo_type;
  params.side = parent.side;
  params.total_qty = parent.total_qty;
  params.lot_size = parent.lot_size;
  params.limit_price = parent.limit_price;
  params.tick_size = parent.tick_size;
  params.start_ts_ms = parent.start_ts_ms;
  params.end_ts_ms = parent.end_ts_ms;
  return params;
}

struct GatewayHarness {
  GatewayHarness()
      : sender(transport, adapter_state),
        server(transport),
        client(transport, adapter_state),
        engine(sender, market, clock) {}

  void ExpectSubmitAccepted(const ParentSubmitRequest& req) {
    const algo::SubmitResult result = engine.SubmitParent(req);
    ASSERT_EQ(result.status, SubmitStatus::kAccepted)
        << result.reject_reason;
    EXPECT_EQ(engine.GetParentState(req.parent_id), ParentState::kActive);
    EXPECT_TRUE(engine.VerifyAllInvariants());
  }

  std::vector<ReportResult> ServerRoundTrip() {
    EXPECT_TRUE(server.ProcessInbound());
    return PumpResponses();
  }

  std::vector<ReportResult> PumpResponses() {
    std::vector<ReportResult> results = client.Pump(engine);
    EXPECT_EQ(client.decode_errors(), 0u);
    EXPECT_EQ(client.unexpected_frames(), 0u);
    EXPECT_EQ(server.last_decode_status(), wire::CodecStatus::kOk);
    EXPECT_EQ(server.last_encode_status(), wire::CodecStatus::kOk);
    EXPECT_TRUE(engine.VerifyAllInvariants());
    return results;
  }

  LoopbackTransport transport;
  GatewayAdapterState adapter_state;
  GatewayOrderSender sender;
  MockGatewayServer server;
  GatewayClientAdapter client;
  MockMarketData market;
  MockClock clock;
  AlgoEngine engine;
};

TEST(GatewayAdapterTest, TwapFullLifecycleCompletes) {
  GatewayHarness h;
  ParentSubmitRequest req = MakeParentRequest(1, AlgoType::kTwap, 1'000);
  req.start_ts_ms = 0;
  req.end_ts_ms = 4'000;
  h.ExpectSubmitAccepted(req);

  const ParentOrder* parent = h.engine.FindParent(1);
  ASSERT_NE(parent, nullptr);
  algo::TwapConfig config;
  config.num_slices = 4;
  config.use_trading_calendar = false;
  const auto plan = algo::TwapExecutor::BuildPlan(
      ParamsFromParent(*parent), config);
  ASSERT_TRUE(plan.has_value());
  ASSERT_TRUE(plan->Valid());
  ASSERT_EQ(plan->slices.size(), 4u);

  std::vector<algo::TimerId> timer_ids;
  ASSERT_EQ(algo::TwapExecutor::ScheduleOnEngine(
                h.engine, 1, *plan, OrderType::kLimit, kLimitPrice,
                &timer_ids),
            4u);
  ASSERT_EQ(timer_ids.size(), 4u);

  TradeId next_trade_id = 1;
  Qty expected_filled = 0;
  for (const algo::TwapSlice& slice : plan->slices) {
    ASSERT_GT(slice.target_qty, 0);
    h.clock.now_ms = slice.fire_ts_ms;
    ASSERT_EQ(h.engine.OnTimerAdvanceTo(h.clock.now_ms), 1u);
    const std::vector<ChildOrderId> active =
        h.engine.ChildTracker().ActiveChildren(1);
    ASSERT_EQ(active.size(), 1u);
    const ChildOrderId child_id = active.front();

    h.ServerRoundTrip();
    std::optional<algo::ChildOrderSnapshot> snap =
        h.engine.ChildTracker().GetSnapshot(child_id);
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->state, ChildState::kLive);
    EXPECT_NE(snap->exchange_order_id, 0u);
    EXPECT_EQ(snap->orig_qty, slice.target_qty);

    const Qty partial = slice.target_qty / 2;
    ASSERT_GT(partial, 0);
    ASSERT_TRUE(h.server.SendFill(child_id, partial, next_trade_id++,
                                  slice.target_qty - partial, kLimitPrice));
    const std::vector<ReportResult> partial_results = h.PumpResponses();
    ASSERT_EQ(partial_results.size(), 1u);
    EXPECT_EQ(partial_results.front().outcome, ReportOutcome::kApplied);
    expected_filled += partial;
    parent = h.engine.FindParent(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_EQ(parent->filled_qty, expected_filled);
    EXPECT_EQ(parent->state, ParentState::kActive);

    ASSERT_TRUE(h.server.SendFill(child_id, slice.target_qty - partial,
                                  next_trade_id++, 0, kLimitPrice));
    const std::vector<ReportResult> full_results = h.PumpResponses();
    ASSERT_EQ(full_results.size(), 1u);
    EXPECT_EQ(full_results.front().outcome, ReportOutcome::kApplied);
    expected_filled += slice.target_qty - partial;

    snap = h.engine.ChildTracker().GetSnapshot(child_id);
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->state, ChildState::kFilled);
    EXPECT_EQ(snap->filled_qty, slice.target_qty);
    EXPECT_EQ(snap->leaves_qty, 0);
    parent = h.engine.FindParent(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_EQ(parent->filled_qty, expected_filled);
    EXPECT_TRUE(h.engine.VerifyAllInvariants());
  }

  parent = h.engine.FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kCompleted);
  EXPECT_EQ(parent->filled_qty, 1'000);
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_EQ(parent->ActiveLeaves(), 0);
  EXPECT_EQ(h.market.own_fill_qty, 1'000);
  EXPECT_EQ(h.market.own_fill_calls, 8u);
  EXPECT_EQ(h.adapter_state.order_id_backfills(), 4u);
  EXPECT_EQ(h.adapter_state.exec_reports_translated(), 12u);
  EXPECT_EQ(h.adapter_state.wire_leaves_mismatches(), 0u);
  EXPECT_EQ(h.adapter_state.unknown_child_frames(), 0u);
  EXPECT_EQ(h.sender.encode_failures(), 0u);
  ASSERT_EQ(h.server.received().size(), 4u);
  for (const wire::OrderMessage& message : h.server.received()) {
    const auto* new_order = std::get_if<wire::NewOrderMessage>(&message);
    ASSERT_NE(new_order, nullptr);
    EXPECT_EQ(new_order->client_order_id,
              ClientOrderIdFor(new_order->request_id));
  }
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, IcebergFullLifecycleCompletes) {
  GatewayHarness h;
  h.ExpectSubmitAccepted(MakeParentRequest(2, AlgoType::kIceberg, 1'000));

  algo::IcebergConfig config;
  config.display_qty = 300;
  config.display_jitter_ratio = 0.0;
  algo::IcebergExecutor executor(config);

  TradeId next_trade_id = 1;
  Qty expected_filled = 0;
  std::size_t slices = 0;
  while (true) {
    const ParentOrder* parent = h.engine.FindParent(2);
    ASSERT_NE(parent, nullptr);
    EXPECT_TRUE(h.engine.VerifyAllInvariants());
    if (parent->state != ParentState::kActive) {
      break;
    }
    ASSERT_LT(++slices, 100u);
    const algo::IcebergDecision decision = executor.NextOrderQty(*parent);
    ASSERT_GT(decision.order_qty, 0);
    ASSERT_LE(decision.order_qty, config.display_qty);

    ChildOrderId child_id = 0;
    ASSERT_TRUE(h.engine.SubmitChildOrder(2, decision.order_qty,
                                          kLimitPrice, OrderType::kLimit,
                                          &child_id));
    h.ServerRoundTrip();
    std::optional<algo::ChildOrderSnapshot> snap =
        h.engine.ChildTracker().GetSnapshot(child_id);
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->state, ChildState::kLive);
    EXPECT_NE(snap->exchange_order_id, 0u);

    const Qty partial =
        decision.order_qty > 100 ? Qty{100} : decision.order_qty;
    if (partial < decision.order_qty) {
      ASSERT_TRUE(h.server.SendFill(child_id, partial, next_trade_id++,
                                    decision.order_qty - partial,
                                    kLimitPrice));
      const std::vector<ReportResult> results = h.PumpResponses();
      ASSERT_EQ(results.size(), 1u);
      EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);
      expected_filled += partial;
      const ParentOrder* mid = h.engine.FindParent(2);
      ASSERT_NE(mid, nullptr);
      EXPECT_EQ(mid->filled_qty, expected_filled);
      EXPECT_LE(mid->ActiveLeaves(), config.display_qty);
    }

    const Qty rest = decision.order_qty -
                     (partial < decision.order_qty ? partial : Qty{0});
    ASSERT_TRUE(h.server.SendFill(child_id, rest, next_trade_id++, 0,
                                  kLimitPrice));
    const std::vector<ReportResult> results = h.PumpResponses();
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);
    expected_filled += rest;

    snap = h.engine.ChildTracker().GetSnapshot(child_id);
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->state, ChildState::kFilled);
    EXPECT_EQ(snap->leaves_qty, 0);
    const ParentOrder* post = h.engine.FindParent(2);
    ASSERT_NE(post, nullptr);
    EXPECT_EQ(post->filled_qty, expected_filled);
    EXPECT_LE(post->ActiveLeaves(), config.display_qty);
    EXPECT_TRUE(h.engine.VerifyAllInvariants());
  }

  const ParentOrder* done = h.engine.FindParent(2);
  ASSERT_NE(done, nullptr);
  EXPECT_EQ(done->state, ParentState::kCompleted);
  EXPECT_EQ(done->filled_qty, 1'000);
  EXPECT_EQ(done->remaining_qty, 0);
  EXPECT_EQ(done->ActiveLeaves(), 0);
  EXPECT_EQ(slices, 4u);
  EXPECT_EQ(executor.RoundsEmitted(), 4u);
  EXPECT_EQ(h.adapter_state.order_id_backfills(), 4u);
  EXPECT_EQ(h.adapter_state.wire_leaves_mismatches(), 0u);
  EXPECT_EQ(h.adapter_state.unknown_child_frames(), 0u);
  EXPECT_EQ(h.sender.encode_failures(), 0u);
  EXPECT_EQ(h.market.own_fill_qty, 1'000);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, PovFullLifecycleCompletes) {
  GatewayHarness h;
  h.ExpectSubmitAccepted(
      MakeParentRequest(3, AlgoType::kPov, 1'000, 0.2));
  h.market.snapshot.cum_market_volume = 4'000;
  h.market.snapshot.cum_other_volume = 4'000;

  algo::PovConfig config;
  config.participation_rate = 0.2;
  config.max_order_qty = 400;
  config.min_order_qty = 0;

  TradeId next_trade_id = 1;
  Qty expected_filled = 0;
  std::size_t child_count = 0;
  while (true) {
    const ParentOrder* parent = h.engine.FindParent(3);
    ASSERT_NE(parent, nullptr);
    EXPECT_TRUE(h.engine.VerifyAllInvariants());
    if (parent->state != ParentState::kActive) {
      break;
    }
    ASSERT_LT(++child_count, 100u);
    const algo::PovDecision decision = algo::PovExecutor::ComputeOrderQty(
        *parent, h.market.snapshot, config);
    ASSERT_GT(decision.order_qty, 0);
    ASSERT_LE(decision.order_qty, config.max_order_qty);

    ChildOrderId child_id = 0;
    ASSERT_TRUE(h.engine.SubmitChildOrder(3, decision.order_qty,
                                          kLimitPrice, OrderType::kLimit,
                                          &child_id));
    h.ServerRoundTrip();
    std::optional<algo::ChildOrderSnapshot> snap =
        h.engine.ChildTracker().GetSnapshot(child_id);
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->state, ChildState::kLive);
    EXPECT_NE(snap->exchange_order_id, 0u);

    const Qty first =
        decision.order_qty > 100 ? Qty{100} : decision.order_qty;
    if (first < decision.order_qty) {
      ASSERT_TRUE(h.server.SendFill(child_id, first, next_trade_id++,
                                    decision.order_qty - first, kLimitPrice));
      const std::vector<ReportResult> results = h.PumpResponses();
      ASSERT_EQ(results.size(), 1u);
      EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);
      expected_filled += first;
      const auto after_first = h.engine.ChildTracker().GetSnapshot(child_id);
      ASSERT_TRUE(after_first.has_value());
      EXPECT_EQ(after_first->state, ChildState::kLive);
    }

    const Qty second = decision.order_qty -
                       (first < decision.order_qty ? first : Qty{0});
    ASSERT_TRUE(h.server.SendFill(child_id, second, next_trade_id++, 0,
                                  kLimitPrice));
    const std::vector<ReportResult> results = h.PumpResponses();
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);
    expected_filled += second;

    EXPECT_EQ(h.market.snapshot.cum_other_volume, 4'000);
    snap = h.engine.ChildTracker().GetSnapshot(child_id);
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->state, ChildState::kFilled);
    EXPECT_EQ(snap->leaves_qty, 0);
    const ParentOrder* post = h.engine.FindParent(3);
    ASSERT_NE(post, nullptr);
    EXPECT_EQ(post->filled_qty, expected_filled);
    EXPECT_TRUE(h.engine.VerifyAllInvariants());
  }

  const ParentOrder* done = h.engine.FindParent(3);
  ASSERT_NE(done, nullptr);
  EXPECT_EQ(done->state, ParentState::kCompleted);
  EXPECT_EQ(done->filled_qty, 1'000);
  EXPECT_EQ(done->remaining_qty, 0);
  EXPECT_EQ(done->ActiveLeaves(), 0);
  EXPECT_EQ(child_count, 3u);
  EXPECT_EQ(h.market.own_fill_qty, 1'000);
  EXPECT_EQ(h.market.own_fill_calls, 6u);
  EXPECT_EQ(h.adapter_state.order_id_backfills(), 3u);
  EXPECT_EQ(h.adapter_state.wire_leaves_mismatches(), 0u);
  EXPECT_EQ(h.adapter_state.unknown_child_frames(), 0u);
  EXPECT_EQ(h.sender.encode_failures(), 0u);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, PendingNewDeferredCancelUsesBackfilledOrderId) {
  GatewayHarness h;
  h.server.auto_ack_new = false;
  h.ExpectSubmitAccepted(MakeParentRequest(10, AlgoType::kTwap, 300));

  ChildOrderId child_id = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(10, 300, kLimitPrice,
                                        OrderType::kLimit, &child_id));
  ASSERT_TRUE(h.engine.CancelParent(10));
  ASSERT_EQ(h.engine.GetParentState(10), ParentState::kCancelling);

  std::optional<algo::ChildOrderSnapshot> snap =
      h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kPendingNew);
  EXPECT_TRUE(snap->cancel_pending_ack);
  EXPECT_EQ(snap->exchange_order_id, 0u);
  EXPECT_EQ(h.sender.cancel_orders_sent(), 0u);
  EXPECT_FALSE(h.sender.last_cancel_order().has_value());
  // Only the new-order frame was placed on the wire; cancel is deferred.
  EXPECT_EQ(h.transport.client_to_server.size(),
            static_cast<std::size_t>(wire::kWireHeaderBytes + 64u));

  h.ServerRoundTrip();
  ASSERT_EQ(h.server.received().size(), 1u);
  const auto* decoded_new =
      std::get_if<wire::NewOrderMessage>(&h.server.received().front());
  ASSERT_NE(decoded_new, nullptr);
  EXPECT_EQ(decoded_new->request_id, child_id);
  EXPECT_EQ(decoded_new->client_order_id, ClientOrderIdFor(child_id));
  const MockGatewayServer::ServerOrder* server_order =
      h.server.FindOrder(child_id);
  ASSERT_NE(server_order, nullptr);
  const OrderId exchange_id = server_order->order_id;
  EXPECT_NE(exchange_id, 0u);

  snap = h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kPendingNew);
  EXPECT_EQ(snap->exchange_order_id, 0u);
  EXPECT_EQ(h.sender.cancel_orders_sent(), 0u);
  EXPECT_EQ(h.adapter_state.order_id_backfills(), 0u);

  ASSERT_TRUE(h.server.SendAck(child_id));
  const std::vector<ReportResult> ack_results = h.PumpResponses();
  ASSERT_EQ(ack_results.size(), 1u);
  EXPECT_EQ(ack_results.front().outcome, ReportOutcome::kApplied);
  EXPECT_TRUE(ack_results.front().should_send_deferred_cancel);
  EXPECT_EQ(ack_results.front().deferred_cancel_req.exchange_order_id,
            exchange_id);

  snap = h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->exchange_order_id, exchange_id);
  EXPECT_EQ(snap->state, ChildState::kPendingCancel);
  EXPECT_EQ(h.adapter_state.order_id_backfills(), 1u);
  EXPECT_EQ(h.sender.cancel_orders_sent(), 1u);
  ASSERT_TRUE(h.sender.last_cancel_order().has_value());
  EXPECT_EQ(h.sender.last_cancel_order()->request_id, child_id);
  EXPECT_EQ(h.sender.last_cancel_order()->order_id, exchange_id);

  h.ServerRoundTrip();
  ASSERT_EQ(h.server.received().size(), 2u);
  const auto* decoded_cancel =
      std::get_if<wire::CancelOrderMessage>(&h.server.received().back());
  ASSERT_NE(decoded_cancel, nullptr);
  EXPECT_EQ(decoded_cancel->request_id, child_id);
  EXPECT_EQ(decoded_cancel->order_id, exchange_id);

  snap = h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kCancelled);
  EXPECT_EQ(snap->leaves_qty, 0);
  const ParentOrder* parent = h.engine.FindParent(10);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kCancelled);
  EXPECT_EQ(parent->filled_qty, 0);
  EXPECT_EQ(parent->remaining_qty, 300);
  EXPECT_EQ(parent->ActiveLeaves(), 0);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, DuplicateFillIsIdempotent) {
  GatewayHarness h;
  h.ExpectSubmitAccepted(MakeParentRequest(11, AlgoType::kTwap, 500));

  ChildOrderId child_id = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(11, 500, kLimitPrice,
                                        OrderType::kLimit, &child_id));
  h.ServerRoundTrip();

  ASSERT_TRUE(h.server.SendFill(child_id, 200, 77, 300, kLimitPrice));
  std::vector<ReportResult> results = h.PumpResponses();
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);

  std::optional<algo::ChildOrderSnapshot> snap =
      h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kLive);
  EXPECT_EQ(snap->filled_qty, 200);
  EXPECT_EQ(snap->leaves_qty, 300);
  const ParentOrder* parent = h.engine.FindParent(11);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->filled_qty, 200);
  EXPECT_EQ(parent->live_leaves, 300);
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_EQ(h.market.own_fill_calls, 1u);
  EXPECT_EQ(h.market.own_fill_qty, 200);
  EXPECT_EQ(h.adapter_state.exec_reports_translated(), 2u);
  EXPECT_EQ(h.adapter_state.duplicate_fills_suppressed(), 0u);

  // Re-send the identical (child_id, trade_id) fill frame on the wire.
  ASSERT_TRUE(h.server.ResendLastExecReport());
  results = h.PumpResponses();
  EXPECT_TRUE(results.empty());
  EXPECT_EQ(h.adapter_state.duplicate_fills_suppressed(), 1u);
  EXPECT_EQ(h.adapter_state.exec_reports_translated(), 2u);

  snap = h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kLive);
  EXPECT_EQ(snap->filled_qty, 200);
  EXPECT_EQ(snap->leaves_qty, 300);
  parent = h.engine.FindParent(11);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->filled_qty, 200);
  EXPECT_EQ(parent->live_leaves, 300);
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_EQ(h.market.own_fill_calls, 1u);
  EXPECT_EQ(h.market.own_fill_qty, 200);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());

  ASSERT_TRUE(h.server.SendFill(child_id, 300, 78, 0, kLimitPrice));
  results = h.PumpResponses();
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);
  snap = h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kFilled);
  EXPECT_EQ(snap->filled_qty, 500);
  EXPECT_EQ(snap->leaves_qty, 0);
  parent = h.engine.FindParent(11);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kCompleted);
  EXPECT_EQ(parent->filled_qty, 500);
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_EQ(h.market.own_fill_calls, 2u);
  EXPECT_EQ(h.market.own_fill_qty, 500);
  EXPECT_EQ(h.adapter_state.wire_leaves_mismatches(), 0u);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, CancelRejectRevertsToLiveWithoutReturningLeaves) {
  GatewayHarness h;
  h.ExpectSubmitAccepted(MakeParentRequest(12, AlgoType::kTwap, 400));

  ChildOrderId child_id = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(12, 400, kLimitPrice,
                                        OrderType::kLimit, &child_id));
  h.ServerRoundTrip();

  h.server.reject_cancel_orders = true;
  ASSERT_TRUE(h.engine.CancelParent(12));
  std::vector<ReportResult> results = h.ServerRoundTrip();
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);

  std::optional<algo::ChildOrderSnapshot> snap =
      h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kLive);
  EXPECT_EQ(snap->filled_qty, 0);
  EXPECT_EQ(snap->leaves_qty, 400);
  const ParentOrder* parent = h.engine.FindParent(12);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kCancelling);
  EXPECT_EQ(parent->filled_qty, 0);
  EXPECT_EQ(parent->live_leaves, 400);
  EXPECT_EQ(parent->pending_cancel_leaves, 0);
  // Cancel reject restores live_leaves; remaining_qty must stay untouched.
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_EQ(parent->ActiveLeaves(), 400);
  EXPECT_EQ(h.adapter_state.rejects_translated(), 1u);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());

  // Retry cancel now that the server accepts it.
  h.server.reject_cancel_orders = false;
  ASSERT_TRUE(h.engine.CancelParent(12));
  results = h.ServerRoundTrip();
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);

  snap = h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kCancelled);
  EXPECT_EQ(snap->leaves_qty, 0);
  parent = h.engine.FindParent(12);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kCancelled);
  EXPECT_EQ(parent->filled_qty, 0);
  EXPECT_EQ(parent->remaining_qty, 400);
  EXPECT_EQ(parent->ActiveLeaves(), 0);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, NewRejectReturnsLeavesToRemainingQty) {
  GatewayHarness h;
  h.ExpectSubmitAccepted(MakeParentRequest(13, AlgoType::kTwap, 300));

  h.server.reject_new_orders = true;
  h.server.new_reject_reason = trading::RejectReason::kInvalidOrder;
  ChildOrderId rejected_child = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(13, 300, kLimitPrice,
                                        OrderType::kLimit, &rejected_child));
  std::vector<ReportResult> results = h.ServerRoundTrip();
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);

  std::optional<algo::ChildOrderSnapshot> snap =
      h.engine.ChildTracker().GetSnapshot(rejected_child);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kRejected);
  EXPECT_EQ(snap->filled_qty, 0);
  EXPECT_EQ(snap->leaves_qty, 0);
  EXPECT_EQ(snap->exchange_order_id, 0u);
  const ParentOrder* parent = h.engine.FindParent(13);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kActive);
  EXPECT_EQ(parent->filled_qty, 0);
  EXPECT_EQ(parent->pending_new_leaves, 0);
  EXPECT_EQ(parent->live_leaves, 0);
  EXPECT_EQ(parent->remaining_qty, 300);
  EXPECT_EQ(parent->ActiveLeaves(), 0);
  EXPECT_EQ(h.adapter_state.rejects_translated(), 1u);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());

  h.server.reject_new_orders = false;
  ChildOrderId next_child = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(13, 300, kLimitPrice,
                                        OrderType::kLimit, &next_child));
  h.ServerRoundTrip();
  ASSERT_TRUE(h.server.SendFill(next_child, 300, 1, 0, kLimitPrice));
  results = h.PumpResponses();
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);
  parent = h.engine.FindParent(13);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kCompleted);
  EXPECT_EQ(parent->filled_qty, 300);
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_EQ(parent->ActiveLeaves(), 0);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, WireLeavesQtyMismatchPausesParent) {
  GatewayHarness h;
  h.ExpectSubmitAccepted(MakeParentRequest(14, AlgoType::kTwap, 400));

  ChildOrderId child_id = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(14, 400, kLimitPrice,
                                        OrderType::kLimit, &child_id));
  h.ServerRoundTrip();

  // Exec qty 100 implies 300 leaves, but the wire claims 200.
  ASSERT_TRUE(h.server.SendFill(child_id, 100, 1, 200, kLimitPrice));
  const std::vector<ReportResult> results = h.client.Pump(h.engine);
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kReconcileMismatch);
  EXPECT_TRUE(results.front().should_pause_parent);
  EXPECT_EQ(h.adapter_state.wire_leaves_mismatches(), 1u);
  EXPECT_EQ(h.client.decode_errors(), 0u);
  EXPECT_EQ(h.server.last_decode_status(), wire::CodecStatus::kOk);
  EXPECT_EQ(h.server.last_encode_status(), wire::CodecStatus::kOk);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());

  const ParentOrder* parent = h.engine.FindParent(14);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kPaused);
  EXPECT_EQ(parent->filled_qty, 0);
  EXPECT_EQ(parent->live_leaves, 400);
  EXPECT_EQ(parent->remaining_qty, 0);

  const std::optional<algo::ChildOrderSnapshot> snap =
      h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kLive);
  EXPECT_EQ(snap->filled_qty, 0);
  EXPECT_EQ(snap->leaves_qty, 400);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, PartialFrameReassemblesAcrossPumpCalls) {
  GatewayHarness h;
  h.server.auto_ack_new = false;
  h.ExpectSubmitAccepted(MakeParentRequest(15, AlgoType::kTwap, 300));

  ChildOrderId child_id = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(15, 300, kLimitPrice,
                                        OrderType::kLimit, &child_id));
  EXPECT_TRUE(h.server.ProcessInbound());
  std::optional<algo::ChildOrderSnapshot> snap =
      h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kPendingNew);

  ASSERT_TRUE(h.server.SendAck(child_id));
  const std::vector<std::byte> frame = h.transport.server_to_client;
  ASSERT_GT(frame.size(), wire::kWireHeaderBytes);
  const std::size_t split = frame.size() / 2;
  h.transport.server_to_client.assign(
      frame.begin(), frame.begin() + static_cast<std::ptrdiff_t>(split));

  std::vector<ReportResult> results = h.client.Pump(h.engine);
  EXPECT_TRUE(results.empty());
  EXPECT_EQ(h.client.decode_errors(), 0u);
  EXPECT_EQ(h.client.unexpected_frames(), 0u);
  EXPECT_EQ(h.transport.server_to_client.size(), split);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
  snap = h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kPendingNew);

  AppendBytes(h.transport.server_to_client,
              std::span<const std::byte>(frame).subspan(split));
  results = h.client.Pump(h.engine);
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);
  EXPECT_EQ(h.client.decode_errors(), 0u);
  EXPECT_EQ(h.client.last_decode_status(), wire::CodecStatus::kOk);
  EXPECT_EQ(h.client.unexpected_frames(), 0u);
  EXPECT_TRUE(h.transport.server_to_client.empty());
  snap = h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kLive);
  EXPECT_NE(snap->exchange_order_id, 0u);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, CorruptedFrameReportsChecksumMismatch) {
  GatewayHarness h;
  h.server.auto_ack_new = false;
  h.ExpectSubmitAccepted(MakeParentRequest(16, AlgoType::kTwap, 300));

  ChildOrderId child_id = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(16, 300, kLimitPrice,
                                        OrderType::kLimit, &child_id));
  EXPECT_TRUE(h.server.ProcessInbound());
  ASSERT_TRUE(h.server.SendAck(child_id));
  ASSERT_FALSE(h.transport.server_to_client.empty());
  // Flip a payload byte: header stays valid, CRC check must fail.
  h.transport.server_to_client.back() ^= std::byte{0x01};

  const std::vector<ReportResult> results = h.client.Pump(h.engine);
  EXPECT_TRUE(results.empty());
  EXPECT_EQ(h.client.decode_errors(), 1u);
  EXPECT_EQ(h.client.last_decode_status(),
            wire::CodecStatus::kChecksumMismatch);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());

  const std::optional<algo::ChildOrderSnapshot> snap =
      h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kPendingNew);
  EXPECT_EQ(snap->leaves_qty, 300);
  const ParentOrder* parent = h.engine.FindParent(16);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kActive);
  EXPECT_EQ(parent->filled_qty, 0);
  EXPECT_EQ(parent->pending_new_leaves, 300);
  EXPECT_EQ(parent->live_leaves, 0);
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

TEST(GatewayAdapterTest, CancelRejectOnPartiallyFilledChildPreservesLeaves) {
  GatewayHarness h;
  h.ExpectSubmitAccepted(MakeParentRequest(17, AlgoType::kTwap, 400));

  ChildOrderId child_id = 0;
  ASSERT_TRUE(h.engine.SubmitChildOrder(17, 400, kLimitPrice,
                                        OrderType::kLimit, &child_id));
  h.ServerRoundTrip();

  ASSERT_TRUE(h.server.SendFill(child_id, 150, 1, 250, kLimitPrice));
  std::vector<ReportResult> results = h.PumpResponses();
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);

  const ParentOrder* parent = h.engine.FindParent(17);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->filled_qty, 150);
  EXPECT_EQ(parent->live_leaves, 250);
  EXPECT_EQ(parent->remaining_qty, 0);

  h.server.reject_cancel_orders = true;
  ASSERT_TRUE(h.engine.CancelParent(17));
  results = h.ServerRoundTrip();
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results.front().outcome, ReportOutcome::kApplied);

  std::optional<algo::ChildOrderSnapshot> snap =
      h.engine.ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->state, ChildState::kLive);
  EXPECT_EQ(snap->filled_qty, 150);
  EXPECT_EQ(snap->leaves_qty, 250);

  parent = h.engine.FindParent(17);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kCancelling);
  EXPECT_EQ(parent->filled_qty, 150);
  EXPECT_EQ(parent->live_leaves, 250);
  EXPECT_EQ(parent->pending_cancel_leaves, 0);
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_EQ(parent->ActiveLeaves(), 250);
  EXPECT_EQ(h.adapter_state.rejects_translated(), 1u);
  EXPECT_TRUE(h.engine.VerifyAllInvariants());
}

}  // namespace
