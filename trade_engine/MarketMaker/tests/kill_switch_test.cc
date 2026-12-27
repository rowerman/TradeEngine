#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include "gateway/protocol/order_wire.h"
#include "mm/cancel_throttler.h"
#include "mm/kill_switch.h"
#include "mm/quote_manager.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace {

using gateway::wire::CancelOrderMessage;
using gateway::wire::ExecReportMessage;
using gateway::wire::ExecType;
using gateway::wire::LogonMessage;
using gateway::wire::HeartbeatMessage;
using gateway::wire::NewOrderMessage;
using gateway::wire::TestRequestMessage;
using gateway::wire::ResendRequestMessage;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;

constexpr SymbolId kSymbol = 7;
constexpr std::uint64_t kAccount = 42;

class StubTransport final : public mm::IStrategyTransport {
 public:
  bool SendLogon(const LogonMessage&) override { return true; }
  bool SendHeartbeat(const HeartbeatMessage&) override { return true; }
  bool SendTestRequest(const TestRequestMessage&) override { return true; }
  bool SendResendRequest(const ResendRequestMessage&) override { return true; }
  bool SendNewOrder(const NewOrderMessage& message) override {
    new_orders.push_back(message);
    return true;
  }
  bool SendCancelOrder(const CancelOrderMessage& message) override {
    cancel_orders.push_back(message);
    return true;
  }
  std::size_t Poll(std::size_t) override { return 0; }
  bool IsConnected() const noexcept override { return true; }

  std::vector<NewOrderMessage> new_orders;
  std::vector<CancelOrderMessage> cancel_orders;
};

ExecReportMessage MakeExec(ExecType type, Side side, std::uint64_t order_id,
                           std::uint64_t request_id, Price price, Qty qty,
                           Qty leaves_qty, std::uint64_t timestamp_ns) {
  return ExecReportMessage{
      .order_id = order_id,
      .request_id = request_id,
      .trade_id = 0,
      .timestamp_ns = timestamp_ns,
      .account_id = kAccount,
      .price = price,
      .qty = qty,
      .exec_price = price,
      .exec_qty = qty - leaves_qty,
      .leaves_qty = leaves_qty,
      .symbol_id = kSymbol,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .exec_type = type,
  };
}

ExecReportMessage MakeAck(const NewOrderMessage& order) {
  return MakeExec(ExecType::kAck, order.side, order.request_id,
                  order.request_id, order.price, order.qty, order.qty, 0);
}

mm::QuoteManagerConfig MakeQuoteConfig() {
  mm::QuoteManagerConfig config;
  config.symbol_id = kSymbol;
  config.account_id = kAccount;
  config.session_id = 1;
  return config;
}

mm::QuoteTarget BothTargets(Price bid_price, Qty bid_qty, Price ask_price,
                            Qty ask_qty) {
  mm::QuoteTarget target;
  target.bid_price = bid_price;
  target.bid_qty = bid_qty;
  target.ask_price = ask_price;
  target.ask_qty = ask_qty;
  return target;
}

void SaturateThrottler(mm::CancelRateThrottler& throttler,
                       std::uint64_t now_ns) {
  for (int i = 0; i < 10; ++i) {
    throttler.RecordNewOrder(now_ns);
  }
  for (int i = 0; i < 10; ++i) {
    throttler.RecordCancel(now_ns);
  }
}

TEST(KillSwitchGuardTest, DefaultsNotTrippedAndAccessors) {
  mm::KillSwitchGuard guard;
  const mm::KillSwitchConfig defaults;
  EXPECT_EQ(guard.config().max_loss, defaults.max_loss);
  EXPECT_EQ(guard.config().max_feed_stale_ns, defaults.max_feed_stale_ns);
  EXPECT_EQ(guard.config().max_consecutive_rejects,
            defaults.max_consecutive_rejects);
  EXPECT_TRUE(guard.config().trip_on_crossed_book);
  EXPECT_TRUE(guard.config().trip_on_unsynced_book);
  EXPECT_TRUE(guard.config().require_manual_reset);
  EXPECT_FALSE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kNone);
  EXPECT_EQ(guard.tripped_at_ns(), 0U);
  EXPECT_EQ(guard.consecutive_rejects(), 0U);
  EXPECT_EQ(guard.cancel_priority(), mm::CancelPriority::kKillSwitch);

  const mm::KillSwitchStatus status = guard.status();
  EXPECT_FALSE(status.tripped);
  EXPECT_EQ(status.reason, mm::KillSwitchReason::kNone);
  EXPECT_EQ(status.tripped_at_ns, 0U);
  EXPECT_EQ(status.consecutive_rejects, 0U);
}

TEST(KillSwitchGuardTest, MaxLossTripsAtThresholdAndNotAbove) {
  mm::KillSwitchGuard guard;
  constexpr std::uint64_t kNow = 1'000;
  EXPECT_FALSE(guard.OnPnlUpdate(-9'999.99, kNow));
  EXPECT_FALSE(guard.is_tripped());
  // Exactly at -max_loss trips (<=).
  EXPECT_TRUE(guard.OnPnlUpdate(-10'000.0, kNow + 1));
  EXPECT_TRUE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kMaxLoss);
  EXPECT_EQ(guard.tripped_at_ns(), kNow + 1);
  EXPECT_EQ(guard.status().reason, mm::KillSwitchReason::kMaxLoss);
  EXPECT_TRUE(guard.status().tripped);
  EXPECT_EQ(guard.status().tripped_at_ns, kNow + 1);
}

TEST(KillSwitchGuardTest, MaxLossTripsOnNonFinitePnl) {
  const std::uint64_t now = 123;
  {
    mm::KillSwitchGuard guard;
    EXPECT_TRUE(guard.OnPnlUpdate(std::numeric_limits<double>::quiet_NaN(),
                                  now));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kMaxLoss);
  }
  {
    mm::KillSwitchGuard guard;
    EXPECT_TRUE(guard.OnPnlUpdate(std::numeric_limits<double>::infinity(),
                                  now));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kMaxLoss);
  }
  {
    mm::KillSwitchGuard guard;
    EXPECT_TRUE(guard.OnPnlUpdate(-std::numeric_limits<double>::infinity(),
                                  now));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kMaxLoss);
  }
}

TEST(KillSwitchGuardTest, FeedStaleTriggersAndFutureTimestampDoesNot) {
  mm::KillSwitchGuard guard;
  constexpr std::uint64_t kNow = 5'000'000'000ULL;
  constexpr std::uint64_t kMaxStale = 1'000'000'000ULL;

  // Exact threshold is not stale (strictly greater trips).
  EXPECT_FALSE(guard.OnFeedCheck(kNow - kMaxStale, kNow));
  // Just past threshold trips.
  EXPECT_TRUE(guard.OnFeedCheck(kNow - kMaxStale - 1, kNow + 1));
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kFeedStale);
  EXPECT_EQ(guard.tripped_at_ns(), kNow + 1);

  {
    // last_feed_ns == 0 is treated as stale even at small timestamps.
    mm::KillSwitchGuard zero_guard;
    EXPECT_TRUE(zero_guard.OnFeedCheck(0, 10));
    EXPECT_EQ(zero_guard.reason(), mm::KillSwitchReason::kFeedStale);
  }
  {
    // Future timestamp (clock skew) does not underflow/trip.
    mm::KillSwitchGuard future_guard;
    EXPECT_FALSE(future_guard.OnFeedCheck(kNow + 500, kNow));
    EXPECT_FALSE(future_guard.is_tripped());
  }
}

TEST(KillSwitchGuardTest, BookAbnormalUnsyncedAndCrossed) {
  constexpr std::uint64_t kNow = 77;
  {
    mm::KillSwitchGuard guard;
    EXPECT_TRUE(guard.OnBookState(false, false, kNow));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
    EXPECT_EQ(guard.tripped_at_ns(), kNow);
  }
  {
    mm::KillSwitchGuard guard;
    EXPECT_TRUE(guard.OnBookState(true, true, kNow));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  }
  {
    mm::KillSwitchGuard guard;
    EXPECT_FALSE(guard.OnBookState(true, false, kNow));
    EXPECT_FALSE(guard.is_tripped());
  }
}

TEST(KillSwitchGuardTest, BookAbnormalChecksAreConfigurable) {
  constexpr std::uint64_t kNow = 99;
  {
    mm::KillSwitchConfig config;
    config.trip_on_unsynced_book = false;
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnBookState(false, false, kNow));
    EXPECT_TRUE(guard.OnBookState(false, true, kNow));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  }
  {
    mm::KillSwitchConfig config;
    config.trip_on_crossed_book = false;
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnBookState(true, true, kNow));
    EXPECT_TRUE(guard.OnBookState(false, true, kNow));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  }
  {
    mm::KillSwitchConfig config;
    config.trip_on_crossed_book = false;
    config.trip_on_unsynced_book = false;
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnBookState(false, true, kNow));
    EXPECT_FALSE(guard.is_tripped());
  }
}

TEST(KillSwitchGuardTest, ConsecutiveRejectsTripAndAcceptResets) {
  mm::KillSwitchConfig config;
  config.max_consecutive_rejects = 3;
  mm::KillSwitchGuard guard(config);

  EXPECT_FALSE(guard.OnOrderReject(1));
  EXPECT_EQ(guard.consecutive_rejects(), 1U);
  EXPECT_FALSE(guard.OnOrderReject(2));
  EXPECT_EQ(guard.consecutive_rejects(), 2U);
  guard.OnOrderAccepted();
  EXPECT_EQ(guard.consecutive_rejects(), 0U);
  EXPECT_FALSE(guard.is_tripped());

  EXPECT_FALSE(guard.OnOrderReject(3));
  EXPECT_FALSE(guard.OnOrderReject(4));
  EXPECT_FALSE(guard.is_tripped());
  EXPECT_TRUE(guard.OnOrderReject(5));
  EXPECT_TRUE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kConsecutiveRejects);
  EXPECT_EQ(guard.tripped_at_ns(), 5U);
  EXPECT_EQ(guard.consecutive_rejects(), 3U);
}

TEST(KillSwitchGuardTest, ManualTripAndManualResetRecovery) {
  mm::KillSwitchGuard guard;
  EXPECT_TRUE(guard.TripManual(500));
  EXPECT_TRUE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kManual);
  EXPECT_EQ(guard.tripped_at_ns(), 500U);
  // Second manual trip does not overwrite latch data.
  EXPECT_TRUE(guard.TripManual(900));
  EXPECT_EQ(guard.tripped_at_ns(), 500U);

  guard.ManualReset();
  EXPECT_FALSE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kNone);
  EXPECT_EQ(guard.tripped_at_ns(), 0U);
  EXPECT_EQ(guard.consecutive_rejects(), 0U);
  EXPECT_EQ(guard.status().reason, mm::KillSwitchReason::kNone);
  // Guard is usable again after reset.
  EXPECT_FALSE(guard.OnPnlUpdate(0.0, 1'000));
  EXPECT_TRUE(guard.TripManual(1'001));
}

TEST(KillSwitchGuardTest, FirstReasonLatchesAndManualResetClearsAll) {
  mm::KillSwitchGuard guard;
  EXPECT_TRUE(guard.OnBookState(false, false, 100));
  ASSERT_TRUE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  EXPECT_EQ(guard.tripped_at_ns(), 100U);

  // Subsequent anomalies return tripped but never overwrite first reason/time.
  EXPECT_TRUE(guard.OnPnlUpdate(-1'000'000.0, 200));
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  EXPECT_EQ(guard.tripped_at_ns(), 100U);

  EXPECT_TRUE(guard.OnFeedCheck(0, 300));
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  EXPECT_EQ(guard.tripped_at_ns(), 100U);

  for (int i = 0; i < 10; ++i) {
    EXPECT_TRUE(guard.OnOrderReject(400 + static_cast<std::uint64_t>(i)));
  }
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  EXPECT_EQ(guard.tripped_at_ns(), 100U);
  EXPECT_EQ(guard.consecutive_rejects(), 10U);

  EXPECT_TRUE(guard.TripManual(500));
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  EXPECT_EQ(guard.tripped_at_ns(), 100U);

  // With require_manual_reset == true, clean checks never clear the latch.
  EXPECT_TRUE(guard.OnPnlUpdate(1.0, 600));
  EXPECT_TRUE(guard.OnFeedCheck(600, 600));
  EXPECT_TRUE(guard.OnBookState(true, false, 600));
  EXPECT_TRUE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  EXPECT_EQ(guard.tripped_at_ns(), 100U);

  guard.ManualReset();
  EXPECT_FALSE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kNone);
  EXPECT_EQ(guard.tripped_at_ns(), 0U);
  EXPECT_EQ(guard.consecutive_rejects(), 0U);
}

TEST(KillSwitchGuardTest, DisabledThresholdsDoNotTrip) {
  {
    mm::KillSwitchConfig config;
    config.max_loss = 0.0;
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnPnlUpdate(-1'000'000'000.0, 1));
    EXPECT_FALSE(guard.is_tripped());
  }
  {
    mm::KillSwitchConfig config;
    config.max_loss = -500.0;
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnPnlUpdate(-1'000'000'000.0, 1));
    EXPECT_FALSE(guard.is_tripped());
  }
  {
    mm::KillSwitchConfig config;
    config.max_feed_stale_ns = 0;
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnFeedCheck(0, 1'000'000'000'000ULL));
    EXPECT_FALSE(guard.is_tripped());
  }
  {
    mm::KillSwitchConfig config;
    config.max_consecutive_rejects = 0;
    mm::KillSwitchGuard guard(config);
    for (int i = 0; i < 100; ++i) {
      EXPECT_FALSE(guard.OnOrderReject(static_cast<std::uint64_t>(i)));
    }
    EXPECT_FALSE(guard.is_tripped());
  }
}

TEST(KillSwitchGuardTest, NonLatchingGuardAutoClearsOwnDomainOnly) {
  mm::KillSwitchConfig config;
  config.require_manual_reset = false;
  mm::KillSwitchGuard guard(config);

  EXPECT_TRUE(guard.OnBookState(false, false, 10));
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  // A clean check in a different domain does not clear.
  EXPECT_TRUE(guard.OnFeedCheck(11, 11));
  EXPECT_TRUE(guard.is_tripped());
  // A clean check in the same domain clears.
  EXPECT_FALSE(guard.OnBookState(true, false, 12));
  EXPECT_FALSE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kNone);
  EXPECT_EQ(guard.tripped_at_ns(), 0U);

  // Manual trip never auto-clears, only ManualReset() clears it.
  EXPECT_TRUE(guard.TripManual(20));
  EXPECT_TRUE(guard.OnBookState(true, false, 21));
  EXPECT_TRUE(guard.OnFeedCheck(21, 21));
  EXPECT_TRUE(guard.OnPnlUpdate(0.0, 21));
  EXPECT_TRUE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kManual);
  guard.ManualReset();
  EXPECT_FALSE(guard.is_tripped());
}

TEST(KillSwitchGuardTest, EvaluateCancelBypassesSaturatedThrottler) {
  constexpr std::uint64_t kNow = 1'000'000'000ULL;
  mm::CancelRateThrottler throttler;
  SaturateThrottler(throttler, kNow);
  ASSERT_EQ(throttler.current_cancel_ratio_bps(kNow), 10'000U);
  ASSERT_EQ(
      throttler.CheckCancel(kNow, mm::CancelPriority::kRoutineQuote),
      mm::ThrottleDecision::kBlockCancelRatio);

  mm::KillSwitchGuard guard;
  EXPECT_EQ(guard.cancel_priority(), mm::CancelPriority::kKillSwitch);
  EXPECT_EQ(guard.EvaluateCancel(throttler, kNow),
            mm::ThrottleDecision::kAllowExempt);
  // Routine cancels remain blocked: the kill switch did not mutate throttler.
  EXPECT_EQ(
      throttler.CheckCancel(kNow, mm::CancelPriority::kRoutineQuote),
      mm::ThrottleDecision::kBlockCancelRatio);
  // Bypass is also effective when the guard is tripped.
  EXPECT_TRUE(guard.TripManual(kNow));
  EXPECT_EQ(guard.EvaluateCancel(throttler, kNow),
            mm::ThrottleDecision::kAllowExempt);
}

TEST(KillSwitchGuardTest, EnforceNoopWhenNotTripped) {
  StubTransport transport;
  mm::QuoteManager qm(MakeQuoteConfig(), transport);
  mm::CancelRateThrottler throttler;
  SaturateThrottler(throttler, 100);

  mm::KillSwitchGuard guard;
  const mm::QuoteUpdateResult result =
      guard.EnforceOnQuoteManager(qm, &throttler, 100);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_TRUE(transport.cancel_orders.empty());
  EXPECT_TRUE(transport.new_orders.empty());
}

TEST(KillSwitchGuardTest, EnforceCancelsAllLiveQuotesInOneCycleBypassingThrottle) {
  constexpr std::uint64_t kNow = 1'000'000'000ULL;
  StubTransport transport;
  mm::QuoteManager qm(MakeQuoteConfig(), transport);

  const mm::QuoteUpdateResult placed =
      qm.UpdateQuotes(BothTargets(9'990, 100, 10'010, 100), kNow);
  ASSERT_TRUE(placed.sent_bid_new);
  ASSERT_TRUE(placed.sent_ask_new);
  ASSERT_EQ(transport.new_orders.size(), 2U);
  for (const NewOrderMessage& order : transport.new_orders) {
    ASSERT_TRUE(qm.OnExecReport(MakeAck(order), kNow + 1));
  }
  ASSERT_EQ(qm.slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
  ASSERT_EQ(qm.slot(Side::kSell).state, mm::QuoteSlotState::kLive);

  mm::CancelRateThrottler throttler;
  SaturateThrottler(throttler, kNow);
  ASSERT_EQ(
      throttler.CheckCancel(kNow, mm::CancelPriority::kRoutineQuote),
      mm::ThrottleDecision::kBlockCancelRatio);

  mm::KillSwitchGuard guard;
  ASSERT_TRUE(guard.OnPnlUpdate(-10'000.0, kNow + 2));

  const mm::QuoteUpdateResult result =
      guard.EnforceOnQuoteManager(qm, &throttler, kNow + 2);
  EXPECT_TRUE(result.sent_bid_cancel);
  EXPECT_TRUE(result.sent_ask_cancel);
  EXPECT_EQ(transport.cancel_orders.size(), 2U);
  EXPECT_EQ(qm.slot(Side::kBuy).state, mm::QuoteSlotState::kPendingCancel);
  EXPECT_EQ(qm.slot(Side::kSell).state, mm::QuoteSlotState::kPendingCancel);

  // Caller checks is_tripped() and blocks new quotes.
  ASSERT_TRUE(guard.is_tripped());
  const std::size_t new_orders_before = transport.new_orders.size();
  if (!guard.is_tripped()) {
    (void)qm.UpdateQuotes(BothTargets(9'990, 100, 10'010, 100), kNow + 3);
  }
  EXPECT_EQ(transport.new_orders.size(), new_orders_before);

  // Even without the caller-side check, the pending-cancel slots refuse new
  // orders within the same cycle.
  const mm::QuoteUpdateResult after =
      qm.UpdateQuotes(BothTargets(9'995, 100, 10'005, 100), kNow + 3);
  EXPECT_FALSE(after.sent_bid_new);
  EXPECT_FALSE(after.sent_ask_new);
  EXPECT_EQ(transport.new_orders.size(), new_orders_before);
}

TEST(KillSwitchGuardTest, EnforceCancelsPendingNewQuotesAndWorksWithoutThrottler) {
  constexpr std::uint64_t kNow = 2'000;
  StubTransport transport;
  mm::QuoteManager qm(MakeQuoteConfig(), transport);

  const mm::QuoteUpdateResult placed =
      qm.UpdateQuotes(BothTargets(9'990, 100, 10'010, 100), kNow);
  ASSERT_TRUE(placed.sent_bid_new);
  ASSERT_TRUE(placed.sent_ask_new);
  ASSERT_EQ(qm.slot(Side::kBuy).state, mm::QuoteSlotState::kPendingNew);
  ASSERT_EQ(qm.slot(Side::kSell).state, mm::QuoteSlotState::kPendingNew);
  ASSERT_EQ(transport.new_orders.size(), 2U);

  mm::KillSwitchGuard guard;
  ASSERT_TRUE(guard.OnFeedCheck(0, kNow));
  ASSERT_TRUE(guard.is_tripped());

  // nullptr throttler path.
  const mm::QuoteUpdateResult result =
      guard.EnforceOnQuoteManager(qm, nullptr, kNow);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  // Deferred cancels are armed on the pending-new slots.
  EXPECT_TRUE(qm.slot(Side::kBuy).cancel_requested);
  EXPECT_TRUE(qm.slot(Side::kSell).cancel_requested);
  EXPECT_TRUE(transport.cancel_orders.empty());

  // Acks arrive: deferred kill-switch cancels fire immediately.
  for (const NewOrderMessage& order : transport.new_orders) {
    ASSERT_TRUE(qm.OnExecReport(MakeAck(order), kNow + 1));
  }
  EXPECT_EQ(transport.cancel_orders.size(), 2U);
  EXPECT_EQ(qm.slot(Side::kBuy).state, mm::QuoteSlotState::kPendingCancel);
  EXPECT_EQ(qm.slot(Side::kSell).state, mm::QuoteSlotState::kPendingCancel);
}

TEST(KillSwitchGuardTest, NonFiniteMaxLossConfigDisablesLossCheck) {
  {
    mm::KillSwitchConfig config;
    config.max_loss = std::numeric_limits<double>::quiet_NaN();
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnPnlUpdate(-1'000'000'000.0, 1));
    EXPECT_FALSE(guard.is_tripped());
  }
  {
    mm::KillSwitchConfig config;
    config.max_loss = std::numeric_limits<double>::infinity();
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnPnlUpdate(-1'000'000'000.0, 1));
    EXPECT_FALSE(guard.is_tripped());
  }
}

TEST(KillSwitchGuardTest, AutoResetForMaxLossFeedStaleAndConsecutiveRejects) {
  {
    mm::KillSwitchConfig config;
    config.require_manual_reset = false;
    mm::KillSwitchGuard guard(config);
    EXPECT_TRUE(guard.OnPnlUpdate(-10'000.0, 10));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kMaxLoss);
    EXPECT_FALSE(guard.OnPnlUpdate(0.0, 11));
    EXPECT_FALSE(guard.is_tripped());
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kNone);
    EXPECT_EQ(guard.tripped_at_ns(), 0U);
  }
  {
    mm::KillSwitchConfig config;
    config.require_manual_reset = false;
    mm::KillSwitchGuard guard(config);
    EXPECT_TRUE(guard.OnFeedCheck(0, 20));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kFeedStale);
    EXPECT_FALSE(guard.OnFeedCheck(21, 21));
    EXPECT_FALSE(guard.is_tripped());
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kNone);
  }
  {
    mm::KillSwitchConfig config;
    config.require_manual_reset = false;
    config.max_consecutive_rejects = 2;
    mm::KillSwitchGuard guard(config);
    EXPECT_FALSE(guard.OnOrderReject(30));
    EXPECT_TRUE(guard.OnOrderReject(31));
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kConsecutiveRejects);
    EXPECT_EQ(guard.consecutive_rejects(), 2U);
    guard.OnOrderAccepted();
    EXPECT_EQ(guard.consecutive_rejects(), 0U);
    EXPECT_FALSE(guard.is_tripped());
    EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kNone);
    EXPECT_EQ(guard.tripped_at_ns(), 0U);
  }
}

TEST(KillSwitchGuardTest, AutoResetPreservesCrossDomainRejectStreak) {
  mm::KillSwitchConfig config;
  config.require_manual_reset = false;
  config.max_consecutive_rejects = 3;
  mm::KillSwitchGuard guard(config);

  EXPECT_TRUE(guard.OnBookState(false, false, 10));
  ASSERT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  for (std::uint64_t i = 0; i < 3; ++i) {
    EXPECT_TRUE(guard.OnOrderReject(11 + i));
  }
  EXPECT_EQ(guard.consecutive_rejects(), 3U);
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kBookAbnormal);
  EXPECT_EQ(guard.tripped_at_ns(), 10U);

  // Book clears, but the rejection streak is still at threshold: stay tripped
  // and transition the reason instead of clearing.
  EXPECT_TRUE(guard.OnBookState(true, false, 20));
  EXPECT_TRUE(guard.is_tripped());
  EXPECT_EQ(guard.reason(), mm::KillSwitchReason::kConsecutiveRejects);
  EXPECT_EQ(guard.tripped_at_ns(), 10U);

  // Clean book checks no longer clear the rejection trip.
  EXPECT_TRUE(guard.OnBookState(true, false, 21));
  EXPECT_TRUE(guard.is_tripped());

  // Accepting an order resets the streak and auto-clears the rejection trip.
  guard.OnOrderAccepted();
  EXPECT_FALSE(guard.is_tripped());
  EXPECT_EQ(guard.consecutive_rejects(), 0U);
}

TEST(KillSwitchGuardTest, EvaluateCancelBypassesRateLimit) {
  constexpr std::uint64_t kNow = 1'000'000'000ULL;
  mm::CancelThrottlerConfig config;
  config.max_cancels_per_window = 1;
  mm::CancelRateThrottler throttler(config);
  throttler.RecordNewOrder(kNow);
  throttler.RecordCancel(kNow);
  ASSERT_EQ(
      throttler.CheckCancel(kNow, mm::CancelPriority::kRoutineQuote),
      mm::ThrottleDecision::kBlockRateLimit);

  mm::KillSwitchGuard guard;
  EXPECT_EQ(guard.EvaluateCancel(throttler, kNow),
            mm::ThrottleDecision::kAllowExempt);
  EXPECT_EQ(
      throttler.CheckCancel(kNow, mm::CancelPriority::kRoutineQuote),
      mm::ThrottleDecision::kBlockRateLimit);
}

TEST(KillSwitchGuardTest, EnforceRecordsCancelsIntoThrottlerWithoutBlocking) {
  constexpr std::uint64_t kNow = 1'000'000'000ULL;
  StubTransport transport;
  mm::QuoteManager qm(MakeQuoteConfig(), transport);
  const mm::QuoteUpdateResult placed =
      qm.UpdateQuotes(BothTargets(9'990, 100, 10'010, 100), kNow);
  ASSERT_TRUE(placed.sent_bid_new);
  ASSERT_TRUE(placed.sent_ask_new);
  for (const NewOrderMessage& order : transport.new_orders) {
    ASSERT_TRUE(qm.OnExecReport(MakeAck(order), kNow + 1));
  }

  mm::CancelRateThrottler throttler;
  SaturateThrottler(throttler, kNow);
  ASSERT_EQ(throttler.cancel_count(kNow + 2), 10U);
  ASSERT_EQ(
      throttler.CheckCancel(kNow + 2, mm::CancelPriority::kRoutineQuote),
      mm::ThrottleDecision::kBlockCancelRatio);

  mm::KillSwitchGuard guard;
  ASSERT_TRUE(guard.OnPnlUpdate(-10'000.0, kNow + 2));
  const mm::QuoteUpdateResult result =
      guard.EnforceOnQuoteManager(qm, &throttler, kNow + 2);
  EXPECT_TRUE(result.sent_bid_cancel);
  EXPECT_TRUE(result.sent_ask_cancel);
  EXPECT_EQ(throttler.cancel_count(kNow + 2), 12U);
  // Saturated throttler still blocks routine cancels afterwards.
  EXPECT_EQ(
      throttler.CheckCancel(kNow + 2, mm::CancelPriority::kRoutineQuote),
      mm::ThrottleDecision::kBlockCancelRatio);
}

TEST(KillSwitchGuardTest, EnforceDoesNotRecordCancelsWhenNotTripped) {
  constexpr std::uint64_t kNow = 1'000'000'000ULL;
  StubTransport transport;
  mm::QuoteManager qm(MakeQuoteConfig(), transport);
  mm::CancelRateThrottler throttler;
  SaturateThrottler(throttler, kNow);

  mm::KillSwitchGuard guard;
  const mm::QuoteUpdateResult result =
      guard.EnforceOnQuoteManager(qm, &throttler, kNow);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_EQ(throttler.cancel_count(kNow), 10U);
  EXPECT_TRUE(transport.cancel_orders.empty());
  EXPECT_TRUE(transport.new_orders.empty());
}

TEST(KillSwitchGuardTest, EnforceMixedLiveAndPendingNewSlots) {
  constexpr std::uint64_t kNow = 3'000;
  StubTransport transport;
  mm::QuoteManager qm(MakeQuoteConfig(), transport);

  const mm::QuoteUpdateResult placed =
      qm.UpdateQuotes(BothTargets(9'990, 100, 10'010, 100), kNow);
  ASSERT_TRUE(placed.sent_bid_new);
  ASSERT_TRUE(placed.sent_ask_new);

  // Ack only the bid: bid becomes kLive, ask stays kPendingNew.
  for (const NewOrderMessage& order : transport.new_orders) {
    if (order.side == Side::kBuy) {
      ASSERT_TRUE(qm.OnExecReport(MakeAck(order), kNow + 1));
    }
  }
  ASSERT_EQ(qm.slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
  ASSERT_EQ(qm.slot(Side::kSell).state, mm::QuoteSlotState::kPendingNew);

  mm::CancelRateThrottler throttler;
  mm::KillSwitchGuard latched;
  ASSERT_TRUE(latched.OnFeedCheck(0, kNow));

  const mm::QuoteUpdateResult result =
      latched.EnforceOnQuoteManager(qm, &throttler, kNow);
  EXPECT_TRUE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_EQ(transport.cancel_orders.size(), 1U);
  EXPECT_EQ(qm.slot(Side::kBuy).state, mm::QuoteSlotState::kPendingCancel);
  EXPECT_EQ(qm.slot(Side::kSell).state, mm::QuoteSlotState::kPendingNew);
  EXPECT_TRUE(qm.slot(Side::kSell).cancel_requested);
  EXPECT_EQ(throttler.cancel_count(kNow), 1U);

  // Ack for the pending-new ask fires its deferred kill-switch cancel.
  for (const NewOrderMessage& order : transport.new_orders) {
    if (order.side == Side::kSell) {
      ASSERT_TRUE(qm.OnExecReport(MakeAck(order), kNow + 2));
    }
  }
  EXPECT_EQ(transport.cancel_orders.size(), 2U);
  EXPECT_EQ(qm.slot(Side::kSell).state, mm::QuoteSlotState::kPendingCancel);
}

}  // namespace
