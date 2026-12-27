#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "mm/local_book_mirror.h"
#include "mm/multi_symbol_mm.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace {

using gateway::wire::CancelOrderMessage;
using gateway::wire::ExecReportMessage;
using gateway::wire::ExecType;
using gateway::wire::HeartbeatMessage;
using gateway::wire::LevelDeltaMessage;
using gateway::wire::LogonMessage;
using gateway::wire::MarketDataMessage;
using gateway::wire::MarketHeartbeatMessage;
using gateway::wire::NewOrderMessage;
using gateway::wire::RejectMessage;
using gateway::wire::ResendRequestMessage;
using gateway::wire::SnapshotBeginMessage;
using gateway::wire::SnapshotEndMessage;
using gateway::wire::SnapshotLevelMessage;
using gateway::wire::TestRequestMessage;
using gateway::wire::TradeMessage;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;

constexpr std::uint64_t kAccount = 42;
constexpr std::uint64_t kSession = 7;
constexpr Price kBaseBid = 100'000;  // 10.00 yuan
constexpr Price kBaseAsk = 100'100;  // 10.01 yuan

class StubTransport final : public mm::IStrategyTransport {
 public:
  bool SendLogon(const LogonMessage&) override { return true; }
  bool SendHeartbeat(const HeartbeatMessage&) override { return true; }
  bool SendTestRequest(const TestRequestMessage&) override { return true; }
  bool SendResendRequest(const ResendRequestMessage&) override {
    resend_requests.push_back(resend_requests.size());
    return accept_resend_requests;
  }
  bool SendNewOrder(const NewOrderMessage& message) override {
    new_orders.push_back(message);
    return accept_new_orders;
  }
  bool SendCancelOrder(const CancelOrderMessage& message) override {
    cancel_orders.push_back(message);
    return accept_cancel_orders;
  }
  std::size_t Poll(std::size_t) override { return 0; }
  bool IsConnected() const noexcept override { return true; }

  std::vector<NewOrderMessage> new_orders;
  std::vector<CancelOrderMessage> cancel_orders;
  std::vector<std::size_t> resend_requests;
  bool accept_new_orders{true};
  bool accept_cancel_orders{true};
  bool accept_resend_requests{true};
};

struct OrderRef {
  SymbolId symbol{0};
  Side side{Side::kBuy};
  std::uint64_t request_id{0};
  std::uint64_t order_id{0};
  Price price{0};
  Qty qty{0};
};

mm::SymbolConfig MakeSymbolConfig(SymbolId symbol_id, Qty base_qty = 100) {
  mm::SymbolConfig config;
  config.symbol_id = symbol_id;
  config.pricer.base_quote_qty = base_qty;
  return config;
}

ExecReportMessage MakeAck(const OrderRef& ref, std::uint64_t now_ns) {
  return ExecReportMessage{
      .order_id = ref.order_id,
      .request_id = ref.request_id,
      .trade_id = 0,
      .timestamp_ns = now_ns,
      .account_id = kAccount,
      .price = ref.price,
      .qty = ref.qty,
      .exec_price = ref.price,
      .exec_qty = 0,
      .leaves_qty = ref.qty,
      .symbol_id = ref.symbol,
      .side = ref.side,
      .order_type = trading::OrderType::kLimit,
      .exec_type = ExecType::kAck,
  };
}

ExecReportMessage MakeFill(const OrderRef& ref, Price exec_price,
                           Qty exec_qty, std::uint64_t trade_id,
                           std::uint64_t now_ns) {
  const Qty leaves = ref.qty > exec_qty ? ref.qty - exec_qty : 0;
  return ExecReportMessage{
      .order_id = ref.order_id,
      .request_id = ref.request_id,
      .trade_id = trade_id,
      .timestamp_ns = now_ns,
      .account_id = kAccount,
      .price = ref.price,
      .qty = ref.qty,
      .exec_price = exec_price,
      .exec_qty = exec_qty,
      .leaves_qty = leaves,
      .symbol_id = ref.symbol,
      .side = ref.side,
      .order_type = trading::OrderType::kLimit,
      .exec_type = ExecType::kFill,
  };
}

ExecReportMessage MakeCanceled(const OrderRef& ref, std::uint64_t now_ns) {
  return ExecReportMessage{
      .order_id = ref.order_id,
      .request_id = ref.request_id,
      .trade_id = 0,
      .timestamp_ns = now_ns,
      .account_id = kAccount,
      .price = ref.price,
      .qty = ref.qty,
      .exec_price = 0,
      .exec_qty = 0,
      .leaves_qty = 0,
      .symbol_id = ref.symbol,
      .side = ref.side,
      .order_type = trading::OrderType::kLimit,
      .exec_type = ExecType::kCanceled,
  };
}

RejectMessage MakeNewOrderReject(const OrderRef& ref, std::uint64_t now_ns) {
  return RejectMessage{
      .request_id = ref.request_id,
      .order_id = ref.order_id,
      .timestamp_ns = now_ns,
      .price = ref.price,
      .qty = ref.qty,
      .symbol_id = ref.symbol,
      .side = ref.side,
      .cmd_type = trading::CmdType::kNewOrder,
      .reason = trading::RejectReason::kNone,
  };
}

void SendSnapshot(mm::MultiSymbolMarketMaker& maker, SymbolId symbol,
                  Price bid_price, Price ask_price, Qty bid_qty, Qty ask_qty,
                  std::uint64_t last_incremental_sequence,
                  std::uint64_t now_ns, std::uint64_t snapshot_id) {
  std::vector<SnapshotLevelMessage> levels;
  levels.push_back(SnapshotLevelMessage{
      .timestamp_ns = now_ns,
      .snapshot_id = snapshot_id,
      .price = bid_price,
      .qty = bid_qty,
      .symbol_id = symbol,
      .order_count = 1,
      .side = Side::kBuy,
      .flags = gateway::wire::kMarketSnapshotFlag,
  });
  levels.push_back(SnapshotLevelMessage{
      .timestamp_ns = now_ns,
      .snapshot_id = snapshot_id,
      .price = ask_price,
      .qty = ask_qty,
      .symbol_id = symbol,
      .order_count = 1,
      .side = Side::kSell,
      .flags = gateway::wire::kMarketSnapshotFlag,
  });

  maker.OnMarketData(
      MarketDataMessage{SnapshotBeginMessage{
          .timestamp_ns = now_ns,
          .snapshot_id = snapshot_id,
          .last_incremental_sequence = last_incremental_sequence,
          .symbol_id = symbol,
          .total_levels = static_cast<std::uint32_t>(levels.size()),
      }},
      0, now_ns);
  for (const SnapshotLevelMessage& level : levels) {
    maker.OnMarketData(MarketDataMessage{level}, 0, now_ns);
  }
  maker.OnMarketData(
      MarketDataMessage{SnapshotEndMessage{
          .timestamp_ns = now_ns,
          .snapshot_id = snapshot_id,
          .symbol_id = symbol,
          .level_count = static_cast<std::uint32_t>(levels.size()),
          .levels_crc32 = mm::ComputeSnapshotLevelsCrc32(levels),
      }},
      0, now_ns);
}

class MultiSymbolTest : public ::testing::Test {
 protected:
  mm::MultiSymbolConfig BaseConfig() const {
    mm::MultiSymbolConfig config;
    config.account_id = kAccount;
    config.session_id = kSession;
    config.max_total_notional = 0.0;
    config.kill_switch.max_loss = 1'000'000.0;
    config.kill_switch.max_feed_stale_ns = 0;
    config.kill_switch.max_consecutive_rejects = 0;
    config.kill_switch.require_manual_reset = true;
    return config;
  }

  void AddTenSymbols(mm::MultiSymbolMarketMaker& maker) {
    for (SymbolId id = 1; id <= 10; ++id) {
      ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(id)));
    }
  }

  void SyncTenSymbols(mm::MultiSymbolMarketMaker& maker, Price bid,
                      Price ask, std::uint64_t now_ns) {
    for (SymbolId id = 1; id <= 10; ++id) {
      SendSnapshot(maker, id, bid, ask, 100, 100, 0, now_ns, id);
    }
  }

  OrderRef MakeRef(const NewOrderMessage& order) {
    return OrderRef{
        .symbol = order.symbol_id,
        .side = order.side,
        .request_id = order.request_id,
        .order_id = next_order_id_++,
        .price = order.price,
        .qty = order.qty,
    };
  }

  std::vector<OrderRef> RefsFrom(std::size_t start_index) {
    std::vector<OrderRef> refs;
    for (std::size_t i = start_index; i < transport_.new_orders.size(); ++i) {
      refs.push_back(MakeRef(transport_.new_orders[i]));
    }
    return refs;
  }

  void AckAll(mm::MultiSymbolMarketMaker& maker,
              const std::vector<OrderRef>& refs, std::uint64_t now_ns) {
    for (const OrderRef& ref : refs) {
      maker.OnExecReport(MakeAck(ref, now_ns), 0, now_ns);
    }
  }

  void ExpectAllSlotsIdle(mm::MultiSymbolMarketMaker& maker, int count) {
    for (SymbolId id = 1; id <= static_cast<SymbolId>(count); ++id) {
      const mm::QuoteManager* qm = maker.quote_manager(id);
      ASSERT_NE(qm, nullptr);
      EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kIdle);
      EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kIdle);
    }
  }

  StubTransport transport_;
  std::uint64_t next_order_id_{1'000'000};
};

TEST_F(MultiSymbolTest, TenSymbolsQuoteIndependently) {
  mm::MultiSymbolMarketMaker maker(BaseConfig(), transport_);
  AddTenSymbols(maker);
  ASSERT_EQ(maker.symbol_count(), 10U);

  constexpr std::uint64_t kNow = 1'000'000;
  for (SymbolId id = 1; id <= 10; ++id) {
    const Price bid = kBaseBid + static_cast<Price>(id - 1) * 10'000;
    SendSnapshot(maker, id, bid, bid + 100, 100, 100, 0, kNow, id);
    const mm::LocalBookMirror* book = maker.book(id);
    ASSERT_NE(book, nullptr);
    EXPECT_TRUE(book->IsSynced());
    ASSERT_NE(maker.pnl_tracker(id), nullptr);
    EXPECT_DOUBLE_EQ(maker.pnl_tracker(id)->snapshot().mark_price,
                     trading::FromFixedPrice(bid + 50));
  }

  EXPECT_EQ(maker.StepAll(kNow + 100), 10U);
  ASSERT_EQ(transport_.new_orders.size(), 20U);

  std::array<int, 11> orders_per_symbol{};
  for (const NewOrderMessage& order : transport_.new_orders) {
    ASSERT_GE(order.symbol_id, 1U);
    ASSERT_LE(order.symbol_id, 10U);
    ++orders_per_symbol[order.symbol_id];
    EXPECT_EQ(order.account_id, kAccount);
    EXPECT_GT(order.price, 0);
    EXPECT_GT(order.qty, 0);
  }
  for (SymbolId id = 1; id <= 10; ++id) {
    EXPECT_EQ(orders_per_symbol[id], 2);
    const mm::QuoteManager* qm = maker.quote_manager(id);
    ASSERT_NE(qm, nullptr);
    EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kPendingNew);
    EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kPendingNew);
    ASSERT_TRUE(qm->slot(Side::kBuy).price < qm->slot(Side::kSell).price);
  }

  const std::vector<OrderRef> refs = RefsFrom(0);
  ASSERT_EQ(refs.size(), 20U);
  AckAll(maker, refs, kNow + 200);
  for (SymbolId id = 1; id <= 10; ++id) {
    const mm::QuoteManager* qm = maker.quote_manager(id);
    ASSERT_NE(qm, nullptr);
    EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
    EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kLive);
  }

  const std::size_t new_before = transport_.new_orders.size();
  EXPECT_EQ(maker.StepAll(kNow + 300), 10U);
  EXPECT_EQ(transport_.new_orders.size(), new_before);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  const mm::GlobalRiskSnapshot risk = maker.global_risk();
  EXPECT_EQ(risk.symbol_count, 10U);
  EXPECT_FALSE(risk.kill_switch_tripped);
  EXPECT_EQ(risk.kill_switch_reason, mm::KillSwitchReason::kNone);
  EXPECT_DOUBLE_EQ(risk.total_gross_notional, 0.0);
  EXPECT_DOUBLE_EQ(risk.total_net_pnl, 0.0);
}

TEST_F(MultiSymbolTest, TotalNetPnlLossAcrossSymbolsCancelsAllInOneCycle) {
  mm::MultiSymbolConfig config = BaseConfig();
  config.kill_switch.max_loss = 500.0;
  mm::MultiSymbolMarketMaker maker(config, transport_);
  AddTenSymbols(maker);

  constexpr std::uint64_t kNow = 2'000'000;
  // Mark price = 9.005 yuan on every symbol.
  SyncTenSymbols(maker, 90'000, 90'100, kNow);

  ASSERT_EQ(maker.StepAll(kNow + 1), 10U);
  ASSERT_EQ(transport_.new_orders.size(), 20U);
  const std::vector<OrderRef> refs = RefsFrom(0);
  ASSERT_EQ(refs.size(), 20U);
  AckAll(maker, refs, kNow + 2);

  std::unordered_map<SymbolId, OrderRef> bid_refs;
  for (const OrderRef& ref : refs) {
    if (ref.side == Side::kBuy) {
      bid_refs[ref.symbol] = ref;
    }
  }
  ASSERT_EQ(bid_refs.size(), 10U);

  std::size_t fills_applied = 0;
  for (SymbolId id = 1; id <= 10; ++id) {
    const OrderRef& ref = bid_refs.at(id);
    // Buying 100 at 10.00 while marked 9.005 loses 99.5 yuan per symbol.
    const ExecReportMessage fill =
        MakeFill(ref, 100'000, 100, 10'000 + id, kNow + 10 + id);
    maker.OnExecReport(fill, 0, kNow + 10 + id);
    ++fills_applied;
    EXPECT_NEAR(maker.pnl_tracker(id)->net_pnl(), -99.5, 1e-9);
    // No single symbol alone breaches max_loss = 500.
    EXPECT_GT(maker.pnl_tracker(id)->net_pnl(), -config.kill_switch.max_loss);
    if (maker.kill_switch().is_tripped()) {
      break;
    }
    if (fills_applied < 5) {
      EXPECT_TRUE(transport_.cancel_orders.empty());
    }
  }

  EXPECT_EQ(fills_applied, 6U);
  EXPECT_TRUE(maker.kill_switch().is_tripped());
  EXPECT_EQ(maker.kill_switch().reason(), mm::KillSwitchReason::kMaxLoss);

  const mm::GlobalRiskSnapshot risk = maker.global_risk();
  EXPECT_TRUE(risk.kill_switch_tripped);
  EXPECT_EQ(risk.kill_switch_reason, mm::KillSwitchReason::kMaxLoss);
  EXPECT_LE(risk.total_net_pnl, -config.kill_switch.max_loss);

  // 6 filled symbols have one live ask left; 4 unfilled have both sides live.
  EXPECT_EQ(transport_.cancel_orders.size(), 14U);
  std::unordered_set<SymbolId> canceled_symbols;
  for (const CancelOrderMessage& cancel : transport_.cancel_orders) {
    canceled_symbols.insert(cancel.symbol_id);
  }
  EXPECT_EQ(canceled_symbols.size(), 10U);

  // Deliver terminal cancels to clear slots, then verify new orders stay blocked.
  for (const OrderRef& ref : refs) {
    maker.OnExecReport(MakeCanceled(ref, kNow + 100), 0, kNow + 100);
  }
  ExpectAllSlotsIdle(maker, 10);

  const std::size_t new_before = transport_.new_orders.size();
  const std::size_t cancel_before = transport_.cancel_orders.size();
  (void)maker.StepAll(kNow + 200);
  for (SymbolId id = 1; id <= 10; ++id) {
    const mm::QuoteUpdateResult result = maker.StepSymbol(id, kNow + 300);
    EXPECT_FALSE(result.sent_bid_new);
    EXPECT_FALSE(result.sent_ask_new);
  }
  EXPECT_EQ(transport_.new_orders.size(), new_before);
  EXPECT_EQ(transport_.cancel_orders.size(), cancel_before);
  EXPECT_TRUE(maker.kill_switch().is_tripped());
}

TEST_F(MultiSymbolTest, GlobalCapitalLimitSuppressesIncreasingAllowsReducing) {
  mm::MultiSymbolConfig config = BaseConfig();
  config.max_total_notional = 6000.0;
  mm::MultiSymbolMarketMaker maker(config, transport_);
  constexpr int kSymbols = 3;
  for (SymbolId id = 1; id <= kSymbols; ++id) {
    ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(id)));
  }

  constexpr std::uint64_t kNow = 3'000'000;
  for (SymbolId id = 1; id <= kSymbols; ++id) {
    SendSnapshot(maker, id, kBaseBid, kBaseAsk, 100, 100, 0, kNow, id);
  }

  ASSERT_EQ(maker.StepAll(kNow + 1),
            static_cast<std::size_t>(kSymbols));
  // Total notional across all sides stays within 6000 yuan, so one side on
  // the third symbol is suppressed.
  ASSERT_EQ(transport_.new_orders.size(), 5U);
  const std::vector<OrderRef> refs = RefsFrom(0);
  ASSERT_EQ(refs.size(), 5U);
  AckAll(maker, refs, kNow + 2);

  std::unordered_map<SymbolId, OrderRef> bid_refs;
  for (const OrderRef& ref : refs) {
    if (ref.side == Side::kBuy) {
      bid_refs[ref.symbol] = ref;
    }
  }
  ASSERT_EQ(bid_refs.size(), 3U);

  // Long 100 on symbols 1 and 2.
  for (SymbolId id = 1; id <= 2; ++id) {
    maker.OnExecReport(
        MakeFill(bid_refs.at(id), 100'000, 100, 20'000 + id, kNow + 10), 0,
        kNow + 10);
    ASSERT_NE(maker.pnl_tracker(id), nullptr);
    EXPECT_EQ(maker.pnl_tracker(id)->position(), 100);
  }
  // Mark the two long symbols up to 40 yuan so position notional alone
  // (~8001 yuan) exceeds the 6000 yuan cap.
  for (SymbolId id = 1; id <= 2; ++id) {
    SendSnapshot(maker, id, 400'000, 400'100, 100, 100, 0, kNow + 15,
                 10 + id);
  }
  EXPECT_FALSE(maker.kill_switch().is_tripped());
  EXPECT_GT(maker.global_risk().total_gross_notional,
            config.max_total_notional);

  // Clear every resting slot to idle.
  for (const OrderRef& ref : refs) {
    maker.OnExecReport(MakeCanceled(ref, kNow + 20), 0, kNow + 20);
  }
  ExpectAllSlotsIdle(maker, kSymbols);

  const std::size_t new_before = transport_.new_orders.size();
  EXPECT_EQ(maker.StepAll(kNow + 30),
            static_cast<std::size_t>(kSymbols));
  ASSERT_EQ(transport_.new_orders.size(), new_before + 2U);

  std::unordered_set<SymbolId> quote_symbols;
  for (std::size_t i = new_before; i < transport_.new_orders.size(); ++i) {
    const NewOrderMessage& order = transport_.new_orders[i];
    // Only inventory-reducing asks for the two long symbols are allowed.
    EXPECT_EQ(order.side, Side::kSell);
    quote_symbols.insert(order.symbol_id);
  }
  EXPECT_EQ(quote_symbols.size(), 2U);
  EXPECT_TRUE(quote_symbols.contains(1));
  EXPECT_TRUE(quote_symbols.contains(2));

  const mm::QuoteManager* flat_qm = maker.quote_manager(3);
  ASSERT_NE(flat_qm, nullptr);
  EXPECT_EQ(flat_qm->slot(Side::kBuy).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(flat_qm->slot(Side::kSell).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(maker.quote_manager(1)->slot(Side::kBuy).state,
            mm::QuoteSlotState::kIdle);
  EXPECT_EQ(maker.quote_manager(1)->slot(Side::kSell).state,
            mm::QuoteSlotState::kPendingNew);
}

TEST_F(MultiSymbolTest, FeedStaleKillSwitchCancelsAllInOneCycle) {
  mm::MultiSymbolConfig config = BaseConfig();
  config.kill_switch.max_feed_stale_ns = 1'000;
  mm::MultiSymbolMarketMaker maker(config, transport_);
  AddTenSymbols(maker);

  constexpr std::uint64_t kNow = 4'000'000;
  SyncTenSymbols(maker, kBaseBid, kBaseAsk, kNow);

  ASSERT_EQ(maker.StepAll(kNow + 1), 10U);
  ASSERT_EQ(transport_.new_orders.size(), 20U);
  const std::vector<OrderRef> refs = RefsFrom(0);
  AckAll(maker, refs, kNow + 2);

  const std::size_t canceled =
      maker.StepAll(kNow + config.kill_switch.max_feed_stale_ns + 100);
  EXPECT_EQ(canceled, 10U);
  EXPECT_TRUE(maker.kill_switch().is_tripped());
  EXPECT_EQ(maker.kill_switch().reason(), mm::KillSwitchReason::kFeedStale);
  ASSERT_EQ(transport_.cancel_orders.size(), 20U);

  std::unordered_set<SymbolId> canceled_symbols;
  for (const CancelOrderMessage& cancel : transport_.cancel_orders) {
    canceled_symbols.insert(cancel.symbol_id);
  }
  EXPECT_EQ(canceled_symbols.size(), 10U);
  EXPECT_EQ(transport_.new_orders.size(), 20U);
}

TEST_F(MultiSymbolTest, ConsecutiveRejectsKillSwitchCancelsAllInOneCycle) {
  mm::MultiSymbolConfig config = BaseConfig();
  config.kill_switch.max_consecutive_rejects = 5;
  mm::MultiSymbolMarketMaker maker(config, transport_);
  AddTenSymbols(maker);

  constexpr std::uint64_t kNow = 5'000'000;
  SyncTenSymbols(maker, kBaseBid, kBaseAsk, kNow);

  ASSERT_EQ(maker.StepAll(kNow + 1), 10U);
  ASSERT_EQ(transport_.new_orders.size(), 20U);
  const std::vector<OrderRef> initial_refs = RefsFrom(0);
  ASSERT_EQ(initial_refs.size(), 20U);
  AckAll(maker, initial_refs, kNow + 2);

  // Free the bid slots while leaving every ask slot live.
  for (const OrderRef& ref : initial_refs) {
    if (ref.side == Side::kBuy) {
      maker.OnExecReport(MakeCanceled(ref, kNow + 3), 0, kNow + 3);
    }
  }

  const std::size_t new_before = transport_.new_orders.size();
  ASSERT_EQ(maker.StepAll(kNow + 4), 10U);
  ASSERT_EQ(transport_.new_orders.size(), new_before + 10U);

  std::unordered_map<SymbolId, OrderRef> new_bids;
  for (const OrderRef& ref : RefsFrom(new_before)) {
    EXPECT_EQ(ref.side, Side::kBuy);
    new_bids[ref.symbol] = ref;
  }
  ASSERT_EQ(new_bids.size(), 10U);

  std::size_t rejects = 0;
  for (SymbolId id = 1; id <= 5; ++id) {
    const OrderRef& ref = new_bids.at(id);
    maker.OnReject(MakeNewOrderReject(ref, kNow + 10 + id), 0, kNow + 10 + id);
    ++rejects;
    if (rejects < 5) {
      EXPECT_FALSE(maker.kill_switch().is_tripped());
      EXPECT_TRUE(transport_.cancel_orders.empty());
    }
  }

  EXPECT_TRUE(maker.kill_switch().is_tripped());
  EXPECT_EQ(maker.kill_switch().reason(),
            mm::KillSwitchReason::kConsecutiveRejects);
  // One live ask per symbol is canceled across all 10 symbols.
  ASSERT_EQ(transport_.cancel_orders.size(), 10U);
  std::unordered_set<SymbolId> canceled_symbols;
  for (const CancelOrderMessage& cancel : transport_.cancel_orders) {
    canceled_symbols.insert(cancel.symbol_id);
  }
  EXPECT_EQ(canceled_symbols.size(), 10U);
  EXPECT_EQ(transport_.new_orders.size(), new_before + 10U);
}

TEST_F(MultiSymbolTest, ManualTripAndResetRecoveryResumesQuoting) {
  mm::MultiSymbolMarketMaker maker(BaseConfig(), transport_);
  AddTenSymbols(maker);

  constexpr std::uint64_t kNow = 6'000'000;
  SyncTenSymbols(maker, kBaseBid, kBaseAsk, kNow);

  ASSERT_EQ(maker.StepAll(kNow + 1), 10U);
  ASSERT_EQ(transport_.new_orders.size(), 20U);
  const std::vector<OrderRef> refs = RefsFrom(0);
  AckAll(maker, refs, kNow + 2);

  EXPECT_TRUE(maker.TripKillSwitch(kNow + 3));
  EXPECT_TRUE(maker.kill_switch().is_tripped());
  EXPECT_EQ(maker.kill_switch().reason(), mm::KillSwitchReason::kManual);
  ASSERT_EQ(transport_.cancel_orders.size(), 20U);

  const std::size_t new_before = transport_.new_orders.size();
  (void)maker.StepAll(kNow + 4);
  EXPECT_EQ(transport_.new_orders.size(), new_before);

  for (const OrderRef& ref : refs) {
    maker.OnExecReport(MakeCanceled(ref, kNow + 5), 0, kNow + 5);
  }
  ExpectAllSlotsIdle(maker, 10);

  (void)maker.StepAll(kNow + 6);
  EXPECT_EQ(transport_.new_orders.size(), new_before);
  EXPECT_TRUE(maker.kill_switch().is_tripped());

  maker.ResetKillSwitch();
  EXPECT_FALSE(maker.kill_switch().is_tripped());
  EXPECT_EQ(maker.kill_switch().reason(), mm::KillSwitchReason::kNone);

  ASSERT_EQ(maker.StepAll(kNow + 7), 10U);
  ASSERT_EQ(transport_.new_orders.size(), new_before + 20U);
  const std::vector<OrderRef> resumed_refs = RefsFrom(new_before);
  AckAll(maker, resumed_refs, kNow + 8);
  for (SymbolId id = 1; id <= 10; ++id) {
    const mm::QuoteManager* qm = maker.quote_manager(id);
    ASSERT_NE(qm, nullptr);
    EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
    EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kLive);
  }
}

TEST_F(MultiSymbolTest, DuplicateAndZeroRegistrationRejectedCleanly) {
  mm::MultiSymbolMarketMaker maker(BaseConfig(), transport_);

  mm::SymbolConfig zero;
  zero.symbol_id = 0;
  EXPECT_FALSE(maker.AddSymbol(zero));
  EXPECT_EQ(maker.symbol_count(), 0U);
  EXPECT_FALSE(maker.HasSymbol(0));

  const mm::SymbolConfig symbol5 = MakeSymbolConfig(5);
  EXPECT_TRUE(maker.AddSymbol(symbol5));
  EXPECT_TRUE(maker.HasSymbol(5));
  EXPECT_EQ(maker.symbol_count(), 1U);

  EXPECT_FALSE(maker.AddSymbol(symbol5));
  EXPECT_EQ(maker.symbol_count(), 1U);

  EXPECT_TRUE(maker.AddSymbol(MakeSymbolConfig(6)));
  EXPECT_TRUE(maker.HasSymbol(6));
  EXPECT_EQ(maker.symbol_count(), 2U);

  EXPECT_EQ(maker.pnl_tracker(99), nullptr);
  EXPECT_EQ(maker.quote_manager(99), nullptr);
  EXPECT_EQ(maker.book(99), nullptr);

  constexpr std::uint64_t kNow = 7'000'000;
  SendSnapshot(maker, 99, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);
  maker.OnMarketData(
      MarketDataMessage{MarketHeartbeatMessage{.timestamp_ns = kNow}}, 0,
      kNow);

  OrderRef unknown{.symbol = 99,
                   .side = Side::kBuy,
                   .request_id = 1,
                   .order_id = 2,
                   .price = kBaseBid,
                   .qty = 100};
  maker.OnExecReport(MakeAck(unknown, kNow), 0, kNow);
  maker.OnReject(MakeNewOrderReject(unknown, kNow), 0, kNow);

  const mm::QuoteUpdateResult result = maker.StepSymbol(99, kNow + 1);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_TRUE(transport_.new_orders.empty());
  EXPECT_TRUE(transport_.cancel_orders.empty());
}

TEST_F(MultiSymbolTest, FairValueWarmupGateBlocksQuotesUntilWarmedUp) {
  mm::MultiSymbolConfig config = BaseConfig();
  config.require_fair_value_warmup = true;
  mm::MultiSymbolMarketMaker maker(config, transport_);

  mm::SymbolConfig symbol_config = MakeSymbolConfig(1);
  symbol_config.fair_value.warmup_samples = 2;
  ASSERT_TRUE(maker.AddSymbol(symbol_config));

  constexpr std::uint64_t kNow = 8'000'000;
  SendSnapshot(maker, 1, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);

  // Repeated StepSymbol calls without new market data must not advance
  // warmup samples.
  for (std::uint64_t step = 1; step <= 3; ++step) {
    const mm::QuoteUpdateResult result =
        maker.StepSymbol(1, kNow + step * 100);
    EXPECT_FALSE(result.sent_bid_new);
    EXPECT_FALSE(result.sent_ask_new);
  }
  EXPECT_TRUE(transport_.new_orders.empty());

  maker.OnMarketData(
      MarketDataMessage{LevelDeltaMessage{
          .timestamp_ns = kNow + 1'000,
          .price = kBaseBid,
          .qty = 200,
          .symbol_id = 1,
          .order_count = 1,
          .side = Side::kBuy,
          .flags = 0,
      }},
      1, kNow + 1'000);
  const mm::QuoteUpdateResult after_one = maker.StepSymbol(1, kNow + 1'100);
  EXPECT_FALSE(after_one.sent_bid_new);
  EXPECT_FALSE(after_one.sent_ask_new);
  EXPECT_TRUE(transport_.new_orders.empty());

  maker.OnMarketData(
      MarketDataMessage{LevelDeltaMessage{
          .timestamp_ns = kNow + 2'000,
          .price = kBaseBid + 50,
          .qty = 100,
          .symbol_id = 1,
          .order_count = 1,
          .side = Side::kBuy,
          .flags = 0,
      }},
      2, kNow + 2'000);
  const mm::QuoteUpdateResult warmed = maker.StepSymbol(1, kNow + 2'100);
  EXPECT_TRUE(warmed.sent_bid_new);
  EXPECT_TRUE(warmed.sent_ask_new);
  EXPECT_EQ(transport_.new_orders.size(), 2U);
}

TEST_F(MultiSymbolTest, SequencedMultiSymbolExecReportsDoNotGap) {
  mm::MultiSymbolMarketMaker maker(BaseConfig(), transport_);
  ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(1)));
  ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(2)));

  constexpr std::uint64_t kNow = 10'000'000;
  SendSnapshot(maker, 1, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);
  SendSnapshot(maker, 2, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 2);
  ASSERT_EQ(maker.StepAll(kNow + 1), 2U);
  const std::vector<OrderRef> refs = RefsFrom(0);
  ASSERT_EQ(refs.size(), 4U);

  OrderRef bid1{};
  OrderRef bid2{};
  for (const OrderRef& ref : refs) {
    if (ref.side != Side::kBuy) {
      continue;
    }
    if (ref.symbol == 1) {
      bid1 = ref;
    } else if (ref.symbol == 2) {
      bid2 = ref;
    }
  }
  ASSERT_EQ(bid1.symbol, 1U);
  ASSERT_EQ(bid2.symbol, 2U);

  maker.OnExecReport(MakeAck(bid1, kNow + 2), 1, kNow + 2);
  maker.OnExecReport(MakeAck(bid2, kNow + 3), 2, kNow + 3);

  EXPECT_TRUE(transport_.resend_requests.empty());
  EXPECT_EQ(maker.quote_manager(1)->slot(Side::kBuy).state,
            mm::QuoteSlotState::kLive);
  EXPECT_EQ(maker.quote_manager(2)->slot(Side::kBuy).state,
            mm::QuoteSlotState::kLive);
}

TEST_F(MultiSymbolTest, DuplicateFillDoesNotDoubleCountPnlOrFees) {
  mm::MultiSymbolConfig config = BaseConfig();
  mm::SymbolConfig symbol_config = MakeSymbolConfig(1);
  symbol_config.fees.maker_fee_bps = 1.0;
  mm::MultiSymbolMarketMaker maker(config, transport_);
  ASSERT_TRUE(maker.AddSymbol(symbol_config));

  constexpr std::uint64_t kNow = 11'000'000;
  SendSnapshot(maker, 1, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);
  ASSERT_EQ(maker.StepAll(kNow + 1), 1U);
  const std::vector<OrderRef> refs = RefsFrom(0);
  ASSERT_EQ(refs.size(), 2U);
  OrderRef bid{};
  for (const OrderRef& ref : refs) {
    if (ref.side == Side::kBuy) {
      bid = ref;
    }
  }
  ASSERT_EQ(bid.side, Side::kBuy);
  maker.OnExecReport(MakeAck(bid, kNow + 2), 0, kNow + 2);

  const ExecReportMessage fill =
      MakeFill(bid, 100'000, 50, 777, kNow + 3);
  maker.OnExecReport(fill, 0, kNow + 3);
  const mm::PnlSnapshot after_first = maker.pnl_tracker(1)->snapshot();
  EXPECT_EQ(after_first.position, 50);
  EXPECT_NE(after_first.total_fees, 0.0);

  maker.OnExecReport(fill, 0, kNow + 4);
  const mm::PnlSnapshot after_second = maker.pnl_tracker(1)->snapshot();
  EXPECT_EQ(after_second.position, 50);
  EXPECT_DOUBLE_EQ(after_second.net_pnl, after_first.net_pnl);
  EXPECT_DOUBLE_EQ(after_second.total_fees, after_first.total_fees);
  EXPECT_EQ(after_second.fill_count, after_first.fill_count);
  EXPECT_EQ(maker.quote_manager(1)->position(), 50);
}

TEST_F(MultiSymbolTest, NonLatchingBookAbnormalNotClearedByCleanSymbol) {
  mm::MultiSymbolConfig config = BaseConfig();
  config.kill_switch.require_manual_reset = false;
  mm::MultiSymbolMarketMaker maker(config, transport_);
  ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(1)));
  ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(2)));

  constexpr std::uint64_t kNow = 12'000'000;
  SendSnapshot(maker, 1, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);
  SendSnapshot(maker, 2, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 2);

  maker.OnMarketData(
      MarketDataMessage{LevelDeltaMessage{
          .timestamp_ns = kNow + 10,
          .price = kBaseAsk + 100,
          .qty = 100,
          .symbol_id = 1,
          .order_count = 1,
          .side = Side::kBuy,
          .flags = 0,
      }},
      1, kNow + 10);
  ASSERT_TRUE(maker.kill_switch().is_tripped());
  ASSERT_EQ(maker.kill_switch().reason(),
            mm::KillSwitchReason::kBookAbnormal);

  maker.OnMarketData(
      MarketDataMessage{LevelDeltaMessage{
          .timestamp_ns = kNow + 20,
          .price = kBaseBid,
          .qty = 150,
          .symbol_id = 2,
          .order_count = 1,
          .side = Side::kBuy,
          .flags = 0,
      }},
      2, kNow + 20);
  EXPECT_TRUE(maker.kill_switch().is_tripped());
  EXPECT_EQ(maker.kill_switch().reason(),
            mm::KillSwitchReason::kBookAbnormal);
}

TEST_F(MultiSymbolTest, CrossSymbolSequenceGapTripsKillSwitchInOneCycle) {
  mm::MultiSymbolMarketMaker maker(BaseConfig(), transport_);
  ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(1)));
  ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(2)));

  constexpr std::uint64_t kNow = 13'000'000;
  SendSnapshot(maker, 1, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);
  SendSnapshot(maker, 2, kBaseBid, kBaseAsk, 100, 100, 1, kNow, 2);
  ASSERT_EQ(maker.StepAll(kNow + 1), 2U);
  const std::vector<OrderRef> refs = RefsFrom(0);
  ASSERT_EQ(refs.size(), 4U);
  AckAll(maker, refs, kNow + 2);
  ASSERT_FALSE(maker.kill_switch().is_tripped());
  ASSERT_TRUE(transport_.cancel_orders.empty());

  // Sequence 2 is contiguous for symbol 2 (last=1) but a gap for symbol 1
  // (last=0), even though the message is for symbol 2.
  maker.OnMarketData(
      MarketDataMessage{LevelDeltaMessage{
          .timestamp_ns = kNow + 10,
          .price = kBaseBid,
          .qty = 150,
          .symbol_id = 2,
          .order_count = 1,
          .side = Side::kBuy,
          .flags = 0,
      }},
      2, kNow + 10);
  EXPECT_TRUE(maker.kill_switch().is_tripped());
  EXPECT_EQ(maker.kill_switch().reason(),
            mm::KillSwitchReason::kBookAbnormal);
  EXPECT_EQ(transport_.cancel_orders.size(), 4U);
}

TEST_F(MultiSymbolTest, GlobalCapitalLimitCountsRestingNotionalAndFlipExcess) {
  {
    mm::MultiSymbolConfig config = BaseConfig();
    config.max_total_notional = 250.0;
    mm::MultiSymbolMarketMaker maker(config, transport_);
    ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(1, 10)));
    ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(2, 10)));

    constexpr std::uint64_t kNow = 14'000'000;
    SendSnapshot(maker, 1, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);
    SendSnapshot(maker, 2, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 2);
    ASSERT_EQ(maker.StepAll(kNow + 1), 2U);
    ASSERT_EQ(transport_.new_orders.size(), 2U);
    for (const NewOrderMessage& order : transport_.new_orders) {
      EXPECT_EQ(order.symbol_id, 1U);
    }

    const std::vector<OrderRef> refs = RefsFrom(0);
    ASSERT_EQ(refs.size(), 2U);
    AckAll(maker, refs, kNow + 2);
    ASSERT_EQ(maker.quote_manager(1)->slot(Side::kBuy).state,
              mm::QuoteSlotState::kLive);
    ASSERT_EQ(maker.quote_manager(1)->slot(Side::kSell).state,
              mm::QuoteSlotState::kLive);

    const std::size_t new_before = transport_.new_orders.size();
    const std::size_t cancel_before = transport_.cancel_orders.size();
    (void)maker.StepSymbol(1, kNow + 3);
    EXPECT_EQ(transport_.new_orders.size(), new_before);
    EXPECT_EQ(transport_.cancel_orders.size(), cancel_before);
  }

  const auto run_flip_case = [&](double cap, bool expect_ask) {
    StubTransport transport;
    mm::MultiSymbolConfig config = BaseConfig();
    config.max_total_notional = cap;
    mm::MultiSymbolMarketMaker maker(config, transport);
    ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(1, 50)));

    constexpr std::uint64_t kNow = 15'000'000;
    SendSnapshot(maker, 1, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);
    ASSERT_EQ(maker.StepAll(kNow + 1), 1U);
    ASSERT_EQ(transport.new_orders.size(), 2U);
    std::vector<OrderRef> refs;
    for (const NewOrderMessage& order : transport.new_orders) {
      refs.push_back(OrderRef{
          .symbol = order.symbol_id,
          .side = order.side,
          .request_id = order.request_id,
          .order_id = next_order_id_++,
          .price = order.price,
          .qty = order.qty,
      });
    }
    for (const OrderRef& ref : refs) {
      maker.OnExecReport(MakeAck(ref, kNow + 2), 0, kNow + 2);
    }
    OrderRef bid{};
    OrderRef ask{};
    for (const OrderRef& ref : refs) {
      if (ref.side == Side::kBuy) {
        bid = ref;
      } else if (ref.side == Side::kSell) {
        ask = ref;
      }
    }
    ASSERT_EQ(bid.side, Side::kBuy);
    ASSERT_EQ(ask.side, Side::kSell);

    maker.OnExecReport(MakeFill(bid, bid.price, 25, 42'001, kNow + 3), 0,
                       kNow + 3);
    ASSERT_EQ(maker.pnl_tracker(1)->position(), 25);
    maker.OnExecReport(MakeCanceled(bid, kNow + 4), 0, kNow + 4);
    maker.OnExecReport(MakeCanceled(ask, kNow + 4), 0, kNow + 4);
    ASSERT_EQ(maker.quote_manager(1)->slot(Side::kBuy).state,
              mm::QuoteSlotState::kIdle);
    ASSERT_EQ(maker.quote_manager(1)->slot(Side::kSell).state,
              mm::QuoteSlotState::kIdle);

    // Mark up to 40 yuan so position notional (~1000) plus the 25-share flip
    // excess (~1000) exceeds the tighter cap.
    SendSnapshot(maker, 1, 400'000, 400'100, 100, 100, 0, kNow + 5, 99);

    const std::size_t new_before = transport.new_orders.size();
    (void)maker.StepSymbol(1, kNow + 6);
    std::size_t new_ask_orders = 0;
    std::size_t new_bid_orders = 0;
    for (std::size_t i = new_before; i < transport.new_orders.size(); ++i) {
      if (transport.new_orders[i].side == Side::kSell) {
        ++new_ask_orders;
      } else {
        ++new_bid_orders;
      }
    }
    if (expect_ask) {
      EXPECT_EQ(new_ask_orders, 1U);
      EXPECT_EQ(maker.quote_manager(1)->slot(Side::kSell).state,
                mm::QuoteSlotState::kPendingNew);
    } else {
      EXPECT_EQ(new_ask_orders, 0U);
      EXPECT_EQ(new_bid_orders, 0U);
      EXPECT_EQ(maker.quote_manager(1)->slot(Side::kSell).state,
                mm::QuoteSlotState::kIdle);
    }
  };

  // Long 25 with a 50-share ask: only the 25-share flip excess is counted.
  // Cap 2800 fits position + bid + 25-share flip excess (~2792) but not the
  // full 50-share ask (~3429).
  run_flip_case(2800.0, true);
  run_flip_case(1300.0, false);
}

TEST_F(MultiSymbolTest, SessionGapGatesQuotingAndRecoversAfterReplay) {
  mm::MultiSymbolMarketMaker maker(BaseConfig(), transport_);
  ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(1)));

  constexpr std::uint64_t kNow = 16'000'000;
  SendSnapshot(maker, 1, kBaseBid, kBaseAsk, 100, 100, 0, kNow, 1);
  ASSERT_TRUE(maker.book(1)->IsSynced());
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kNormal);

  OrderRef dummy{.symbol = 1,
                 .side = Side::kBuy,
                 .request_id = 999'001,
                 .order_id = 999'002,
                 .price = kBaseBid,
                 .qty = 1};

  // Contiguous seq 1 advances the session.
  maker.OnExecReport(MakeAck(dummy, kNow + 1), 1, kNow + 1);
  EXPECT_TRUE(transport_.resend_requests.empty());
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kNormal);

  // Gap (seq 1 -> seq 3) emits a resend request and enters kResending.
  maker.OnExecReport(MakeAck(dummy, kNow + 2), 3, kNow + 2);
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kResending);

  // Quoting is gated while recovery is in progress.
  const mm::QuoteUpdateResult blocked = maker.StepSymbol(1, kNow + 3);
  EXPECT_FALSE(blocked.sent_bid_new);
  EXPECT_FALSE(blocked.sent_ask_new);
  EXPECT_TRUE(transport_.new_orders.empty());

  // Contiguous replay (seq 2, seq 3) clears the recovery state.
  maker.OnExecReport(MakeAck(dummy, kNow + 4), 2, kNow + 4);
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kNormal);
  maker.OnExecReport(MakeAck(dummy, kNow + 5), 3, kNow + 5);
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kNormal);

  // Quoting resumes once recovered.
  const mm::QuoteUpdateResult resumed = maker.StepSymbol(1, kNow + 6);
  EXPECT_TRUE(resumed.sent_bid_new);
  EXPECT_TRUE(resumed.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);

  // A subsequent gap (seq 5) emits a second resend request even though the
  // first one was never explicitly completed.
  maker.OnExecReport(MakeAck(dummy, kNow + 7), 5, kNow + 7);
  EXPECT_EQ(transport_.resend_requests.size(), 2U);
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kResending);

  // CompleteResend clears the resend gate.
  maker.CompleteResend(kNow + 8);
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kNormal);

  // A failed SendResendRequest must not wedge resend_in_flight_.
  transport_.accept_resend_requests = false;
  maker.OnExecReport(MakeAck(dummy, kNow + 9), 7, kNow + 9);
  ASSERT_EQ(transport_.resend_requests.size(), 3U);
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kNormal);

  transport_.accept_resend_requests = true;
  maker.OnExecReport(MakeAck(dummy, kNow + 10), 8, kNow + 10);
  EXPECT_EQ(transport_.resend_requests.size(), 4U);
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kResending);
  maker.CompleteResend(kNow + 11);
  EXPECT_EQ(maker.recovery_state(), mm::RecoveryState::kNormal);
}

TEST_F(MultiSymbolTest, SameStepTwoSidedNotionalCapDoesNotDoubleSpendHeadroom) {
  mm::MultiSymbolConfig config = BaseConfig();
  config.max_total_notional = 150.0;
  mm::MultiSymbolMarketMaker maker(config, transport_);
  ASSERT_TRUE(maker.AddSymbol(MakeSymbolConfig(1, 1)));

  constexpr std::uint64_t kNow = 17'000'000;
  constexpr Price kBid100 = 1'000'000;   // 100.00 yuan
  constexpr Price kAsk1001 = 1'001'000;  // 100.10 yuan
  SendSnapshot(maker, 1, kBid100, kAsk1001, 100, 100, 0, kNow, 1);
  ASSERT_TRUE(maker.book(1)->IsSynced());

  const mm::QuoteUpdateResult result = maker.StepSymbol(1, kNow + 1);
  // Each side needs ~100 yuan of headroom, so the 150 yuan cap admits only
  // one side.
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_EQ(transport_.new_orders[0].side, Side::kBuy);
  EXPECT_EQ(maker.quote_manager(1)->slot(Side::kBuy).state,
            mm::QuoteSlotState::kPendingNew);
  EXPECT_EQ(maker.quote_manager(1)->slot(Side::kSell).state,
            mm::QuoteSlotState::kIdle);
}

}  // namespace
