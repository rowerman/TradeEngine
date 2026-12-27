#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "surveillance/detectors/auction_detector.h"
#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertEvent;
using surveillance::AuctionConfig;
using surveillance::AuctionDetector;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;
using trading::AccountId;
using trading::OrderId;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::SeqNum;
using trading::SessionPhase;
using trading::Side;
using trading::SymbolId;

constexpr SymbolId kSymbol = 7;
constexpr std::uint64_t kBaseTs = 1'000'000'000ULL;
constexpr std::uint64_t kMs = 1'000'000ULL;
constexpr std::uint64_t kSec = 1'000'000'000ULL;

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
  std::vector<AlertEvent> alerts;
};

SurveillanceEvent MakeSessionPhase(SymbolId symbol, SessionPhase phase,
                                   SeqNum seq, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kSessionPhaseChange;
  event.symbol_id = symbol;
  event.session_phase = phase;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeOrderNew(AccountId account, SymbolId symbol,
                               OrderId order_id, Side side, Price price,
                               Qty qty, SessionPhase phase, SeqNum seq,
                               std::uint64_t ts,
                               OrderType order_type = OrderType::kLimit) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderNew;
  event.account_id = account;
  event.symbol_id = symbol;
  event.order_id = order_id;
  event.side = side;
  event.price = price;
  event.qty = qty;
  event.session_phase = phase;
  event.order_type = order_type;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeOrderCancel(AccountId account, SymbolId symbol,
                                  OrderId order_id, SessionPhase phase,
                                  SeqNum seq, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderCancel;
  event.account_id = account;
  event.symbol_id = symbol;
  event.order_id = order_id;
  event.session_phase = phase;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeOrderReject(AccountId account, SymbolId symbol,
                                  OrderId order_id, SessionPhase phase,
                                  SeqNum seq, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderReject;
  event.account_id = account;
  event.symbol_id = symbol;
  event.order_id = order_id;
  event.session_phase = phase;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeReferencePrice(SymbolId symbol, Price ref_price,
                                     SessionPhase phase, SeqNum seq,
                                     std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kReferencePrice;
  event.symbol_id = symbol;
  event.reference_price = ref_price;
  event.session_phase = phase;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeGap(SeqNum seq, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kGap;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

// Builds a crossing closing-auction book whose indicative clearing price is
// 10200 before the large buy is cancelled and 10000 afterwards (~196 bps).
void BuildClosingAuctionDiveBook(AuctionDetector& detector, SeqNum& seq,
                                 std::uint64_t ts) {
  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, ts));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 1, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                ts + 100 * kMs));
  detector.OnEvent(MakeOrderNew(202, kSymbol, 2, Side::kBuy, 10100, 1000,
                                SessionPhase::kClosingAuction, ++seq,
                                ts + 200 * kMs));
  detector.OnEvent(MakeOrderNew(303, kSymbol, 3, Side::kSell, 10000, 1000,
                                SessionPhase::kClosingAuction, ++seq,
                                ts + 300 * kMs));
  detector.OnEvent(MakeOrderNew(404, kSymbol, 4, Side::kSell, 10200, 1000,
                                SessionPhase::kClosingAuction, ++seq,
                                ts + 400 * kMs));
}

TEST(AuctionDetectorTest, ClosingAuctionLateLargeCancelBuiltInDive) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  BuildClosingAuctionDiveBook(detector, seq, t0);
  const SeqNum cancel_seq = ++seq;
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 1,
                                   SessionPhase::kClosingAuction, cancel_seq,
                                   t0 + 50 * kSec));

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.rule, RuleKind::kAuctionManipulation);
  EXPECT_EQ(alert.severity, Severity::kHigh);
  EXPECT_EQ(alert.account_id, 101u);
  EXPECT_EQ(alert.counterparty_id, 0u);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 2u);  // order 1 submission seq
  EXPECT_EQ(alert.evidence_seq_end, cancel_seq);
  EXPECT_GT(alert.score, 150.0);
  EXPECT_FALSE(std::string(alert.summary).empty());
  EXPECT_EQ(detector.alert_count(), 1u);
  EXPECT_EQ(detector.tracked_order_count(), 3u);
}

TEST(AuctionDetectorTest, ExternalRefDropAfterLargeCancelTriggersOnce) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeReferencePrice(kSymbol, 10000,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + kSec));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 10, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 10,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 10 * kSec));
  // External ref is unchanged by the cancel, so no alert yet.
  EXPECT_TRUE(sink.alerts.empty());

  const SeqNum ref_seq = ++seq;
  detector.OnEvent(MakeReferencePrice(kSymbol, 9800,
                                      SessionPhase::kClosingAuction, ref_seq,
                                      t0 + 15 * kSec));
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kAuctionManipulation);
  EXPECT_EQ(sink.alerts[0].account_id, 101u);
  EXPECT_EQ(sink.alerts[0].symbol_id, kSymbol);
  EXPECT_EQ(sink.alerts[0].evidence_seq_start, 3u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_end, ref_seq);
  EXPECT_NE(std::string(sink.alerts[0].summary).find("ref_update"),
            std::string::npos);

  // Subsequent reference price updates must not double-fire.
  detector.OnEvent(MakeReferencePrice(kSymbol, 9600,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + 20 * kSec));
  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(AuctionDetectorTest, OpeningAuctionCancelReferenceJumpTriggers) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kOpeningAuction, ++seq, t0));
  detector.SetReferencePrice(kSymbol, 10000, t0 + kSec, ++seq);
  detector.OnEvent(MakeOrderNew(55, kSymbol, 20, Side::kBuy, 11000, 1500,
                                SessionPhase::kOpeningAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderCancel(55, kSymbol, 20,
                                   SessionPhase::kOpeningAuction, ++seq,
                                   t0 + 5 * kSec));
  EXPECT_TRUE(sink.alerts.empty());

  const SeqNum ref_seq = ++seq;
  detector.SetReferencePrice(kSymbol, 10500, t0 + 8 * kSec, ref_seq);

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.rule, RuleKind::kAuctionManipulation);
  EXPECT_EQ(alert.severity, Severity::kCritical);  // 500 bps >= 2 * 150
  EXPECT_EQ(alert.account_id, 55u);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 3u);
  EXPECT_EQ(alert.evidence_seq_end, ref_seq);
  EXPECT_GT(alert.score, 495.0);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(AuctionDetectorTest, SmallAuctionCancelProducesNoAlert) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeReferencePrice(kSymbol, 10000,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + kSec));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 30, Side::kBuy, 11000, 999,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 30,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 5 * kSec));
  detector.OnEvent(MakeReferencePrice(kSymbol, 9800,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + 8 * kSec));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(AuctionDetectorTest, CancelDuringContinuousProducesNoAlert) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  BuildClosingAuctionDiveBook(detector, seq, t0);
  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kContinuous, ++seq,
                       t0 + 10 * kSec));
  // Phase transition out of auction cleared the resting book.
  EXPECT_EQ(detector.tracked_order_count(), 0u);
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 1,
                                   SessionPhase::kContinuous, ++seq,
                                   t0 + 11 * kSec));

  // Orders/cancels submitted directly in continuous never arm the detector.
  detector.OnEvent(MakeOrderNew(101, kSymbol, 40, Side::kBuy, 11000, 5000,
                                SessionPhase::kContinuous, ++seq,
                                t0 + 12 * kSec));
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 40,
                                   SessionPhase::kContinuous, ++seq,
                                   t0 + 13 * kSec));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(AuctionDetectorTest, SmallReferenceSwingProducesNoAlert) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeReferencePrice(kSymbol, 10000,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + kSec));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 50, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 50,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 5 * kSec));
  // 100 bps < 150 bps threshold.
  detector.OnEvent(MakeReferencePrice(kSymbol, 9900,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + 8 * kSec));
  EXPECT_TRUE(sink.alerts.empty());

  // After the late cancel window expires, a large move no longer counts.
  detector.OnEvent(MakeReferencePrice(kSymbol, 8000,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + 5 * kSec + 61 * kSec));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(AuctionDetectorTest, PhaseTransitionToClosedClearsBook) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  BuildClosingAuctionDiveBook(detector, seq, t0);
  EXPECT_EQ(detector.tracked_symbol_count(), 1u);
  EXPECT_EQ(detector.tracked_order_count(), 4u);

  detector.OnEvent(MakeSessionPhase(kSymbol, SessionPhase::kClosed, ++seq,
                                    t0 + 60 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  // Cancel after close and reference price drop find no pending cancel.
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 1, SessionPhase::kClosed,
                                   ++seq, t0 + 61 * kSec));
  detector.OnEvent(MakeReferencePrice(kSymbol, 9000, SessionPhase::kClosed,
                                      ++seq, t0 + 62 * kSec));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(AuctionDetectorTest, GapClearsTaintedStatePreservesAlertIds) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  BuildClosingAuctionDiveBook(detector, seq, t0);
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 1,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 50 * kSec));
  ASSERT_EQ(sink.alerts.size(), 1u);
  const std::uint64_t first_alert_id = sink.alerts[0].alert_id;
  EXPECT_EQ(detector.alert_count(), 1u);

  detector.OnEvent(MakeGap(++seq, t0 + 51 * kSec));
  EXPECT_EQ(detector.tracked_symbol_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);

  const std::uint64_t rebuild_ts = t0 + 100 * kSec;
  BuildClosingAuctionDiveBook(detector, seq, rebuild_ts);
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 1,
                                   SessionPhase::kClosingAuction, ++seq,
                                   rebuild_ts + 50 * kSec));
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].alert_id, first_alert_id + 1);
  EXPECT_EQ(detector.alert_count(), 2u);
}

TEST(AuctionDetectorTest, InvalidInputsAndOwnerMismatchHandledSafely) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeReferencePrice(kSymbol, 10000,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + kSec));

  detector.OnEvent(MakeOrderNew(0, kSymbol, 60, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 61, Side::kBuy, 0, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 62, Side::kBuy, 11000, 0,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 63, Side::kBuy, -100, -5,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 64, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec, OrderType::kMarket));
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  detector.OnEvent(MakeOrderNew(101, kSymbol, 65, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 3 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 1u);

  // Owner/symbol mismatches must neither erase nor alert.
  detector.OnEvent(MakeOrderCancel(999, kSymbol, 65,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 4 * kSec));
  detector.OnEvent(MakeOrderReject(999, kSymbol, 65,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 5 * kSec));
  detector.OnEvent(MakeOrderReject(101, kSymbol + 1, 65,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 5 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 1u);

  // Unknown order and invalid reference prices are harmless.
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 777,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 6 * kSec));
  detector.SetReferencePrice(kSymbol, 0, t0 + 7 * kSec, ++seq);
  detector.SetReferencePrice(kSymbol, -50, t0 + 7 * kSec, ++seq);

  // Matching reject removes the resting order.
  detector.OnEvent(MakeOrderReject(101, kSymbol, 65,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 8 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());

  detector.OnEvent(MakeOrderNew(101, kSymbol, 66, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 9 * kSec));
  detector.Reset();
  EXPECT_EQ(detector.tracked_symbol_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(AuctionDetectorTest, GlobalLruCapsRespected) {
  AuctionConfig config;
  config.max_symbols = 2;
  config.max_orders = 4;
  config.max_orders_per_symbol = 2;
  RecordingSink sink;
  AuctionDetector detector(config, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  for (SymbolId symbol = 1; symbol <= 5; ++symbol) {
    detector.OnEvent(
        MakeSessionPhase(symbol, SessionPhase::kClosingAuction, ++seq,
                         t0 + symbol * kMs));
    for (std::uint32_t i = 0; i < 2; ++i) {
      const OrderId order_id =
          static_cast<OrderId>(symbol * 10 + i + 1);
      detector.OnEvent(MakeOrderNew(
          100 + symbol, symbol, order_id, Side::kBuy, 10000 + i, 500,
          SessionPhase::kClosingAuction, ++seq,
          t0 + symbol * kMs + (i + 1) * 1000));
    }
  }

  EXPECT_EQ(detector.tracked_symbol_count(), 2u);
  EXPECT_LE(detector.tracked_symbol_count(), config.max_symbols);
  EXPECT_LE(detector.tracked_order_count(), config.max_orders);
  EXPECT_EQ(detector.tracked_order_count(), config.max_orders);
}

TEST(AuctionDetectorTest, GlobalPhaseChangeTransitionsAndClearsAllSymbols) {
  constexpr SymbolId kSymbol2 = 8;
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  // Symbol 1: large cancel leaves a pending cancel armed (external ref flat).
  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeReferencePrice(kSymbol, 10000,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + kSec));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 1, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 1,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 3 * kSec));

  // Symbol 2: resting book.
  detector.OnEvent(
      MakeSessionPhase(kSymbol2, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeOrderNew(202, kSymbol2, 2, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.tracked_symbol_count(), 2u);
  EXPECT_EQ(detector.tracked_order_count(), 1u);

  // Global phase change (symbol_id == 0) must transition existing symbols.
  detector.OnEvent(MakeSessionPhase(0, SessionPhase::kContinuous, ++seq,
                                    t0 + 10 * kSec));
  EXPECT_EQ(detector.tracked_symbol_count(), 2u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  // Pending cancel was cleared by the transition: a reference drop is ignored.
  detector.OnEvent(MakeReferencePrice(kSymbol, 8000,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + 12 * kSec));
  EXPECT_TRUE(sink.alerts.empty());

  // Symbol 2 is now in continuous phase, so auction-only orders are ignored.
  detector.OnEvent(MakeOrderNew(202, kSymbol2, 3, Side::kBuy, 11000, 2000,
                                SessionPhase::kContinuous, ++seq,
                                t0 + 13 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(AuctionDetectorTest, SymbolLruEvictionCleansUpOrphanedOrders) {
  constexpr SymbolId kSymbol2 = 8;
  AuctionConfig config;
  config.max_symbols = 1;
  config.max_orders = 100;
  config.max_orders_per_symbol = 100;
  RecordingSink sink;
  AuctionDetector detector(config, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 1, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + kSec));
  detector.OnEvent(MakeOrderNew(102, kSymbol, 2, Side::kSell, 10000, 1000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 2u);

  // Creating a second symbol evicts the first; its orders must not linger.
  detector.OnEvent(
      MakeSessionPhase(kSymbol2, SessionPhase::kClosingAuction, ++seq, t0));
  EXPECT_EQ(detector.tracked_symbol_count(), 1u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  detector.OnEvent(MakeOrderNew(202, kSymbol2, 3, Side::kBuy, 11000, 500,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 3 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 1u);

  // Cancelling the evicted symbol's order is a harmless no-op.
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 1,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 4 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
  EXPECT_TRUE(sink.alerts.empty());
}

TEST(AuctionDetectorTest, OrderLruEvictionRemovesVictimFromSymbolBook) {
  AuctionConfig config;
  config.max_symbols = 10;
  config.max_orders = 2;
  config.max_orders_per_symbol = 10;
  RecordingSink sink;
  AuctionDetector detector(config, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 1, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + kSec));
  detector.OnEvent(MakeOrderNew(202, kSymbol, 2, Side::kSell, 10000, 1000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  // Forces eviction of order 1 from orders_ and from the symbol's book.
  detector.OnEvent(MakeOrderNew(303, kSymbol, 3, Side::kSell, 10200, 1000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 3 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 2u);

  // If order 1 lingered in the book, the book would still cross and this
  // large cancel would move the built-in indicative price enough to alert.
  detector.OnEvent(MakeOrderCancel(303, kSymbol, 3,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 4 * kSec));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(AuctionDetectorTest, RepeatedAddCancelChurnStaysBounded) {
  AuctionConfig config;
  config.max_symbols = 4;
  config.max_orders = 16;
  config.max_orders_per_symbol = 4;
  RecordingSink sink;
  AuctionDetector detector(config, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  OrderId next_id = 1;
  for (std::uint32_t i = 0; i < 1000; ++i) {
    const OrderId order_id = ++next_id;
    const std::uint64_t ts = t0 + (i + 1) * 2 * kMs;
    detector.OnEvent(MakeOrderNew(101, kSymbol, order_id, Side::kBuy, 11000,
                                  2000, SessionPhase::kClosingAuction, ++seq,
                                  ts));
    detector.OnEvent(MakeOrderCancel(101, kSymbol, order_id,
                                     SessionPhase::kClosingAuction, ++seq,
                                     ts + kMs));
    ASSERT_EQ(detector.tracked_order_count(), 0u);
  }
  EXPECT_EQ(detector.tracked_symbol_count(), 1u);

  // Per-symbol book cap still evicts oldest entries after churn.
  const std::uint64_t ts = t0 + 2000 * kSec;
  for (std::uint32_t i = 0; i < config.max_orders_per_symbol + 1; ++i) {
    detector.OnEvent(MakeOrderNew(
        101, kSymbol, ++next_id, Side::kBuy, 11000, 500,
        SessionPhase::kClosingAuction, ++seq, ts + i * kMs));
  }
  EXPECT_EQ(detector.tracked_order_count(), config.max_orders_per_symbol);
}

TEST(AuctionDetectorTest, EstimatorAlertThenExternalRefDoesNotDoubleFire) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  BuildClosingAuctionDiveBook(detector, seq, t0);
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 1,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 50 * kSec));
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);

  // An immediate estimator alert must not arm a second external-ref alert.
  detector.OnEvent(MakeReferencePrice(kSymbol, 9800,
                                      SessionPhase::kClosingAuction, ++seq,
                                      t0 + 51 * kSec));
  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(AuctionDetectorTest, ReferencePriceFallsBackToEventPrice) {
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  SurveillanceEvent ref_event = MakeReferencePrice(
      kSymbol, 0, SessionPhase::kClosingAuction, ++seq, t0 + kSec);
  ref_event.price = 10000;
  detector.OnEvent(ref_event);

  detector.OnEvent(MakeOrderNew(101, kSymbol, 10, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderCancel(101, kSymbol, 10,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 3 * kSec));
  EXPECT_TRUE(sink.alerts.empty());

  const SeqNum ref_seq = ++seq;
  detector.OnEvent(MakeReferencePrice(kSymbol, 9800,
                                      SessionPhase::kClosingAuction, ref_seq,
                                      t0 + 4 * kSec));
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_start, 3u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_end, ref_seq);
  EXPECT_GT(sink.alerts[0].score, 195.0);
  EXPECT_LT(sink.alerts[0].score, 205.0);
}

TEST(AuctionDetectorTest, ReusedOrderIdAcrossSymbolsCleansOldBook) {
  constexpr SymbolId kSymbol2 = 8;
  RecordingSink sink;
  AuctionDetector detector(AuctionConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t t0 = kBaseTs;

  detector.OnEvent(
      MakeSessionPhase(kSymbol, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeOrderNew(101, kSymbol, 1, Side::kBuy, 11000, 2000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + kSec));
  detector.OnEvent(MakeOrderNew(202, kSymbol, 2, Side::kSell, 10000, 1000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 2 * kSec));
  detector.OnEvent(MakeOrderNew(303, kSymbol, 3, Side::kSell, 10500, 1000,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 3 * kSec));

  // Reuse order_id 1 on another symbol; symbol 1's book entry must be gone.
  detector.OnEvent(
      MakeSessionPhase(kSymbol2, SessionPhase::kClosingAuction, ++seq, t0));
  detector.OnEvent(MakeOrderNew(404, kSymbol2, 1, Side::kBuy, 11000, 500,
                                SessionPhase::kClosingAuction, ++seq,
                                t0 + 4 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 3u);

  // If order 1 were still in symbol 1's book, the book would cross and this
  // large sell cancel would shift the indicative price enough to alert.
  detector.OnEvent(MakeOrderCancel(303, kSymbol, 3,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 5 * kSec));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.tracked_order_count(), 2u);

  // The reused id now belongs to symbol 2 and cancels cleanly.
  detector.OnEvent(MakeOrderCancel(404, kSymbol2, 1,
                                   SessionPhase::kClosingAuction, ++seq,
                                   t0 + 6 * kSec));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
}

}  // namespace
