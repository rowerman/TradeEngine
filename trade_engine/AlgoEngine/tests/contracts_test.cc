#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <optional>
#include <type_traits>
#include <vector>

#include "algo/interfaces.h"
#include "algo/types.h"

namespace {

using algo::CancelChildRequest;
using algo::ChildOrderRequest;
using algo::ChildOrderSnapshot;
using algo::ChildState;
using algo::ContinuousMsToWallMs;
using algo::ExecutionReport;
using algo::IMarketDataView;
using algo::IClock;
using algo::IOrderSender;
using algo::IsInContinuousTrading;
using algo::MarketSnapshot;
using algo::ReportKind;
using algo::TimestampMs;
using algo::WallMsToContinuousMs;
using algo::WallMsToContinuousMsClamped;
using algo::kAfternoonCloseMs;
using algo::kAfternoonDurationMs;
using algo::kAfternoonOpenMs;
using algo::kMorningCloseMs;
using algo::kMorningDurationMs;
using algo::kMorningOpenMs;
using algo::kTotalTradingDurationMs;

constexpr TimestampMs Wall(int hour, int minute, int second = 0,
                           int millis = 0) {
  return ((hour * 60 + minute) * 60 + second) * 1000LL + millis;
}

// ---------------------------------------------------------------------------
// Interface mock implementations compile & behave.
// ---------------------------------------------------------------------------
class MockOrderSender final : public IOrderSender {
 public:
  bool connected{true};
  bool accept_new{true};
  std::vector<ChildOrderRequest> sent_new;
  std::vector<CancelChildRequest> sent_cancel;

  bool SendNewOrder(const ChildOrderRequest& req) override {
    if (!connected || !accept_new) {
      return false;
    }
    sent_new.push_back(req);
    return true;
  }

  bool SendCancelOrder(const CancelChildRequest& req) override {
    if (!connected) {
      return false;
    }
    sent_cancel.push_back(req);
    return true;
  }

  bool IsConnected() const noexcept override { return connected; }
};

class MockMarketDataView final : public IMarketDataView {
 public:
  std::map<algo::SymbolId, MarketSnapshot> snapshots;
  std::map<algo::SymbolId, algo::Qty> own_fills;

  bool GetSnapshot(algo::SymbolId symbol_id,
                   MarketSnapshot& out) const noexcept override {
    const auto it = snapshots.find(symbol_id);
    if (it == snapshots.end()) {
      return false;
    }
    out = it->second;
    return out.valid;
  }

  void RecordOwnFill(algo::SymbolId symbol_id,
                     algo::Qty fill_qty) noexcept override {
    own_fills[symbol_id] += fill_qty;
    auto it = snapshots.find(symbol_id);
    if (it != snapshots.end()) {
      it->second.cum_other_volume -= fill_qty;
      if (it->second.cum_other_volume < 0) {
        it->second.cum_other_volume = 0;
      }
    }
  }
};

class MockClock final : public IClock {
 public:
  TimestampMs now{0};
  TimestampMs NowMs() const noexcept override { return now; }
};

// ---------------------------------------------------------------------------
// Domain contracts
// ---------------------------------------------------------------------------
TEST(ContractsTest, InterfaceMocksCompileAndBehave) {
  MockOrderSender sender;
  EXPECT_TRUE(sender.IsConnected());

  ChildOrderRequest req{};
  req.parent_id = 1;
  req.child_id = 11;
  req.symbol_id = 600'000;
  req.account_id = 42;
  req.side = algo::Side::kBuy;
  req.order_type = algo::OrderType::kLimit;
  req.price = 1'000;
  req.qty = 100;
  req.submit_ts_ms = 1234;

  EXPECT_TRUE(sender.SendNewOrder(req));
  ASSERT_EQ(sender.sent_new.size(), 1U);
  EXPECT_EQ(sender.sent_new[0].child_id, 11U);

  // SendNewOrder == false has no side effects.
  sender.accept_new = false;
  EXPECT_FALSE(sender.SendNewOrder(req));
  EXPECT_EQ(sender.sent_new.size(), 1U);

  sender.accept_new = true;
  CancelChildRequest cancel{};
  cancel.parent_id = 1;
  cancel.child_id = 11;
  cancel.exchange_order_id = 9001;
  cancel.symbol_id = 600'000;
  cancel.request_ts_ms = 1300;
  EXPECT_TRUE(sender.SendCancelOrder(cancel));
  ASSERT_EQ(sender.sent_cancel.size(), 1U);
  EXPECT_EQ(sender.sent_cancel[0].exchange_order_id, 9001U);

  sender.connected = false;
  EXPECT_FALSE(sender.IsConnected());
  EXPECT_FALSE(sender.SendNewOrder(req));
  EXPECT_FALSE(sender.SendCancelOrder(cancel));
  EXPECT_EQ(sender.sent_new.size(), 1U);
  EXPECT_EQ(sender.sent_cancel.size(), 1U);

  IOrderSender& sender_iface = sender;
  EXPECT_FALSE(sender_iface.IsConnected());

  MockMarketDataView view;
  MarketSnapshot snap{};
  snap.best_bid = 990;
  snap.best_ask = 1'010;
  snap.bid_qty = 500;
  snap.ask_qty = 600;
  snap.limit_up_price = 1'100;
  snap.limit_down_price = 900;
  snap.reference_price = 1'000;
  snap.cum_market_volume = 10'000;
  snap.cum_other_volume = 9'000;
  snap.valid = true;
  view.snapshots[600'000] = snap;

  MarketSnapshot out{};
  EXPECT_TRUE(view.GetSnapshot(600'000, out));
  EXPECT_TRUE(out.valid);
  EXPECT_EQ(out.cum_other_volume, 9'000);
  EXPECT_FALSE(view.GetSnapshot(1, out));

  view.RecordOwnFill(600'000, 2'500);
  ASSERT_TRUE(view.GetSnapshot(600'000, out));
  EXPECT_EQ(out.cum_other_volume, 6'500);
  EXPECT_EQ(view.own_fills[600'000], 2'500);

  IMarketDataView& view_iface = view;
  view_iface.RecordOwnFill(600'000, 1'000);
  ASSERT_TRUE(view.GetSnapshot(600'000, out));
  EXPECT_EQ(out.cum_other_volume, 5'500);

  MockClock clock;
  IClock& clock_iface = clock;
  EXPECT_EQ(clock_iface.NowMs(), 0);
  clock.now = 1'734'000'000'000LL;
  EXPECT_EQ(clock_iface.NowMs(), 1'734'000'000'000LL);
}

TEST(ContractsTest, EnumUnderlyingTypes) {
  static_assert(sizeof(algo::AlgoType) == 1);
  static_assert(sizeof(algo::ParentState) == 1);
  static_assert(sizeof(algo::ChildState) == 1);
  static_assert(sizeof(ReportKind) == 1);
  static_assert(
      std::is_same_v<std::underlying_type_t<algo::AlgoType>, std::uint8_t>);
  static_assert(
      std::is_same_v<std::underlying_type_t<algo::ParentState>, std::uint8_t>);
  static_assert(
      std::is_same_v<std::underlying_type_t<ChildState>, std::uint8_t>);
  static_assert(
      std::is_same_v<std::underlying_type_t<ReportKind>, std::uint8_t>);
  EXPECT_NE(static_cast<std::uint8_t>(ReportKind::kCancelReject),
            static_cast<std::uint8_t>(ReportKind::kCanceled));
  EXPECT_NE(static_cast<std::uint8_t>(ReportKind::kCancelReject),
            static_cast<std::uint8_t>(ReportKind::kNewReject));
  EXPECT_EQ(static_cast<std::uint8_t>(ReportKind::kAck), 0);
  EXPECT_EQ(static_cast<std::uint8_t>(ReportKind::kFill), 1);
  EXPECT_EQ(static_cast<std::uint8_t>(ReportKind::kNewReject), 3);
  EXPECT_EQ(static_cast<std::uint8_t>(ReportKind::kCancelReject), 4);
  EXPECT_EQ(static_cast<std::uint8_t>(algo::AlgoType::kSniperSweep), 4);
  EXPECT_EQ(static_cast<std::uint8_t>(ChildState::kRejected), 5);
  EXPECT_EQ(static_cast<std::uint8_t>(algo::ParentState::kRejected), 7);
}

TEST(ContractsTest, ReusedTradingCommonTypes) {
  static_assert(std::is_same_v<algo::Price, trading::Price>);
  static_assert(std::is_same_v<algo::Qty, trading::Qty>);
  static_assert(std::is_same_v<algo::OrderId, trading::OrderId>);
  static_assert(std::is_same_v<algo::TradeId, trading::TradeId>);
  static_assert(std::is_same_v<algo::AccountId, trading::AccountId>);
  static_assert(std::is_same_v<algo::SymbolId, trading::SymbolId>);
  static_assert(std::is_same_v<algo::Side, trading::Side>);
  static_assert(std::is_same_v<algo::OrderType, trading::OrderType>);
  static_assert(algo::kPriceScale == trading::kPriceScale);
  static_assert(algo::kPriceTick == trading::kPriceTick);
  static_assert(std::is_same_v<algo::TimestampMs, std::int64_t>);
}

TEST(ContractsTest, StructDefaultsAndLayout) {
  static_assert(std::is_trivially_copyable_v<ChildOrderRequest>);
  static_assert(std::is_trivially_copyable_v<CancelChildRequest>);
  static_assert(std::is_trivially_copyable_v<ExecutionReport>);
  static_assert(std::is_trivially_copyable_v<ChildOrderSnapshot>);
  static_assert(std::is_trivially_copyable_v<MarketSnapshot>);
  static_assert(std::is_standard_layout_v<ChildOrderSnapshot>);

  const ChildOrderRequest req{};
  EXPECT_EQ(req.parent_id, 0U);
  EXPECT_EQ(req.child_id, 0U);
  EXPECT_EQ(req.price, 0);
  EXPECT_EQ(req.qty, 0);
  EXPECT_EQ(req.side, algo::Side::kBuy);
  EXPECT_EQ(req.order_type, algo::OrderType::kLimit);

  const ExecutionReport report{};
  EXPECT_EQ(report.kind, ReportKind::kAck);
  EXPECT_EQ(report.reject_reason, 0U);

  const ChildOrderSnapshot snap{};
  EXPECT_EQ(snap.parent_id, 0U);
  EXPECT_EQ(snap.child_id, 0U);
  EXPECT_EQ(snap.exchange_order_id, 0U);
  EXPECT_EQ(snap.symbol_id, 0U);
  EXPECT_EQ(snap.side, algo::Side::kBuy);
  EXPECT_EQ(snap.order_type, algo::OrderType::kLimit);
  EXPECT_EQ(snap.price, 0);
  EXPECT_EQ(snap.orig_qty, 0);
  EXPECT_EQ(snap.filled_qty, 0);
  EXPECT_EQ(snap.leaves_qty, 0);
  EXPECT_EQ(snap.state, ChildState::kPendingNew);
  EXPECT_FALSE(snap.cancel_pending_ack);
  EXPECT_EQ(snap.last_update_ts_ms, 0);

  const MarketSnapshot market{};
  EXPECT_FALSE(market.valid);
  EXPECT_EQ(market.limit_up_price, 0);
  EXPECT_EQ(market.limit_down_price, 0);
  EXPECT_EQ(market.cum_other_volume, 0);
}

// ---------------------------------------------------------------------------
// A-share continuous trading calendar
// ---------------------------------------------------------------------------
TEST(TradingCalendarTest, Constants) {
  static_assert(kMorningOpenMs == 34'200'000);
  static_assert(kMorningCloseMs == 41'400'000);
  static_assert(kAfternoonOpenMs == 46'800'000);
  static_assert(kAfternoonCloseMs == 54'000'000);
  static_assert(kMorningDurationMs == 7'200'000);
  static_assert(kAfternoonDurationMs == 7'200'000);
  static_assert(kTotalTradingDurationMs == 14'400'000);
  EXPECT_EQ(kMorningOpenMs, Wall(9, 30));
  EXPECT_EQ(kMorningCloseMs, Wall(11, 30));
  EXPECT_EQ(kAfternoonOpenMs, Wall(13, 0));
  EXPECT_EQ(kAfternoonCloseMs, Wall(15, 0));
}

TEST(TradingCalendarTest, MorningSessionMapping) {
  EXPECT_TRUE(IsInContinuousTrading(Wall(9, 30)));
  EXPECT_EQ(WallMsToContinuousMs(Wall(9, 30)), 0);
  EXPECT_EQ(WallMsToContinuousMs(Wall(10, 0)), 1'800'000);
  EXPECT_EQ(WallMsToContinuousMs(Wall(11, 29, 59, 999)), 7'199'999);
  EXPECT_EQ(WallMsToContinuousMsClamped(Wall(9, 30)), 0);
  EXPECT_EQ(WallMsToContinuousMsClamped(Wall(10, 0)), 1'800'000);
}

TEST(TradingCalendarTest, ExactBoundaries) {
  // Before open.
  EXPECT_FALSE(IsInContinuousTrading(Wall(9, 29, 59, 999)));
  EXPECT_EQ(WallMsToContinuousMs(Wall(9, 29, 59, 999)), std::nullopt);
  EXPECT_EQ(WallMsToContinuousMsClamped(Wall(9, 29, 59, 999)), 0);
  EXPECT_EQ(WallMsToContinuousMsClamped(0), 0);

  // Morning close is excluded.
  EXPECT_FALSE(IsInContinuousTrading(kMorningCloseMs));
  EXPECT_EQ(WallMsToContinuousMs(kMorningCloseMs), std::nullopt);
  EXPECT_EQ(WallMsToContinuousMsClamped(kMorningCloseMs), kMorningDurationMs);

  // Afternoon open is included.
  EXPECT_TRUE(IsInContinuousTrading(kAfternoonOpenMs));
  EXPECT_EQ(WallMsToContinuousMs(kAfternoonOpenMs), kMorningDurationMs);

  // Afternoon close is excluded.
  EXPECT_FALSE(IsInContinuousTrading(kAfternoonCloseMs));
  EXPECT_EQ(WallMsToContinuousMs(kAfternoonCloseMs), std::nullopt);
  EXPECT_EQ(WallMsToContinuousMsClamped(kAfternoonCloseMs),
            kTotalTradingDurationMs);
  EXPECT_EQ(WallMsToContinuousMsClamped(Wall(15, 0, 1)),
            kTotalTradingDurationMs);
}

TEST(TradingCalendarTest, LunchBreakSkipped) {
  // Every instant in [11:30, 13:00) is not continuous and collapses to the
  // session boundary offset.
  for (TimestampMs t = kMorningCloseMs; t < kAfternoonOpenMs; t += 60'000) {
    EXPECT_FALSE(IsInContinuousTrading(t));
    EXPECT_EQ(WallMsToContinuousMs(t), std::nullopt);
    EXPECT_EQ(WallMsToContinuousMsClamped(t), kMorningDurationMs);
  }
  // 11:29:59.999 immediately precedes the break; 13:00 immediately follows it,
  // and they are adjacent on the continuous axis.
  EXPECT_EQ(WallMsToContinuousMs(Wall(11, 29, 59, 999)), 7'199'999);
  EXPECT_EQ(WallMsToContinuousMs(Wall(13, 0)), 7'200'000);
}

TEST(TradingCalendarTest, AfternoonSessionMapping) {
  EXPECT_TRUE(IsInContinuousTrading(Wall(13, 0)));
  EXPECT_TRUE(IsInContinuousTrading(Wall(14, 0)));
  EXPECT_TRUE(IsInContinuousTrading(Wall(14, 59, 59, 999)));
  EXPECT_EQ(WallMsToContinuousMs(Wall(13, 0)), 7'200'000);
  EXPECT_EQ(WallMsToContinuousMs(Wall(13, 0, 0, 1)), 7'200'001);
  EXPECT_EQ(WallMsToContinuousMs(Wall(14, 0)), 10'800'000);
  EXPECT_EQ(WallMsToContinuousMs(Wall(14, 59, 59, 999)), 14'399'999);
  EXPECT_EQ(WallMsToContinuousMsClamped(Wall(14, 0)), 10'800'000);
}

TEST(TradingCalendarTest, OutOfRangeWallClockTimestamps) {
  // Negative wall-clock timestamps (before midnight / before open).
  for (TimestampMs t : {TimestampMs{-1}, TimestampMs{-1'000'000}}) {
    EXPECT_FALSE(IsInContinuousTrading(t));
    EXPECT_EQ(WallMsToContinuousMs(t), std::nullopt);
    EXPECT_EQ(WallMsToContinuousMsClamped(t), 0);
  }

  // >= 24h timestamps (beyond the trading day).
  for (TimestampMs t : {Wall(24, 0), Wall(25, 0)}) {
    EXPECT_FALSE(IsInContinuousTrading(t));
    EXPECT_EQ(WallMsToContinuousMs(t), std::nullopt);
    EXPECT_EQ(WallMsToContinuousMsClamped(t), kTotalTradingDurationMs);
  }

  // Exact upper edge of the lunch break (one ms before afternoon open).
  constexpr TimestampMs kLunchEndEdge = Wall(12, 59, 59, 999);
  static_assert(kLunchEndEdge == kAfternoonOpenMs - 1);
  EXPECT_FALSE(IsInContinuousTrading(kLunchEndEdge));
  EXPECT_EQ(WallMsToContinuousMs(kLunchEndEdge), std::nullopt);
  EXPECT_EQ(WallMsToContinuousMsClamped(kLunchEndEdge), kMorningDurationMs);
}

TEST(TradingCalendarTest, ContinuousToWallMapping) {
  EXPECT_EQ(ContinuousMsToWallMs(-1), std::nullopt);
  EXPECT_EQ(ContinuousMsToWallMs(kTotalTradingDurationMs + 1), std::nullopt);
  EXPECT_EQ(ContinuousMsToWallMs(0), Wall(9, 30));
  EXPECT_EQ(ContinuousMsToWallMs(1'800'000), Wall(10, 0));
  EXPECT_EQ(ContinuousMsToWallMs(kMorningDurationMs - 1),
            Wall(11, 29, 59, 999));
  EXPECT_EQ(ContinuousMsToWallMs(kMorningDurationMs), Wall(13, 0));
  EXPECT_EQ(ContinuousMsToWallMs(kMorningDurationMs + 1), Wall(13, 0, 0, 1));
  EXPECT_EQ(ContinuousMsToWallMs(kTotalTradingDurationMs - 1),
            Wall(14, 59, 59, 999));
  EXPECT_EQ(ContinuousMsToWallMs(kTotalTradingDurationMs), Wall(15, 0));
}

TEST(TradingCalendarTest, RoundTripInvariance) {
  // Sample valid wall timestamps in both sessions.
  for (TimestampMs t = kMorningOpenMs; t < kMorningCloseMs; t += 60'000) {
    const auto cont = WallMsToContinuousMs(t);
    ASSERT_TRUE(cont.has_value());
    const auto back = ContinuousMsToWallMs(*cont);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, t);
  }
  for (TimestampMs t = kAfternoonOpenMs; t < kAfternoonCloseMs; t += 60'000) {
    const auto cont = WallMsToContinuousMs(t);
    ASSERT_TRUE(cont.has_value());
    const auto back = ContinuousMsToWallMs(*cont);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, t);
  }

  // Sub-second edge samples.
  for (TimestampMs t : {Wall(9, 30, 0, 1), Wall(10, 15, 23, 456),
                        Wall(11, 29, 59, 999), Wall(13, 0, 0, 1),
                        Wall(14, 59, 59, 999)}) {
    const auto cont = WallMsToContinuousMs(t);
    ASSERT_TRUE(cont.has_value());
    const auto back = ContinuousMsToWallMs(*cont);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, t);
  }

  // Reverse direction across the full continuous range.
  for (TimestampMs cont = 0; cont < kTotalTradingDurationMs; cont += 60'000) {
    const auto wall = ContinuousMsToWallMs(cont);
    ASSERT_TRUE(wall.has_value());
    EXPECT_TRUE(IsInContinuousTrading(*wall));
    const auto back = WallMsToContinuousMs(*wall);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, cont);
  }
}

}  // namespace
