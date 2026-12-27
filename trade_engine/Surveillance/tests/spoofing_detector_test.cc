#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "surveillance/detectors/spoofing_detector.h"
#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertEvent;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SpoofingConfig;
using surveillance::SpoofingDetector;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;
using trading::AccountId;
using trading::OrderId;
using trading::Price;
using trading::Qty;
using trading::SeqNum;
using trading::Side;
using trading::SymbolId;

constexpr AccountId kSpoofer = 42;
constexpr AccountId kCounterparty = 99;
constexpr SymbolId kSymbol = 1;
constexpr std::uint64_t kBaseTs = 1'000'000'000ULL;
constexpr std::uint64_t kMs = 1'000'000ULL;

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
  std::vector<AlertEvent> alerts;
};

SurveillanceEvent MakeBookTop(SymbolId symbol, Side side, Price price, Qty qty,
                              SeqNum seq, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kBookTop;
  event.symbol_id = symbol;
  event.side = side;
  event.price = price;
  event.qty = qty;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeOrder(SurveillanceEventKind kind, AccountId account,
                            SymbolId symbol, Side side, OrderId order_id,
                            Price price, Qty qty, SeqNum seq,
                            std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = kind;
  event.account_id = account;
  event.symbol_id = symbol;
  event.side = side;
  event.order_id = order_id;
  event.price = price;
  event.qty = qty;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeTrade(AccountId aggressor, AccountId maker,
                            SymbolId symbol, Side aggressor_side, Price price,
                            Qty qty, SeqNum seq, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kTrade;
  event.account_id = aggressor;
  event.counterparty_id = maker;
  event.symbol_id = symbol;
  event.side = aggressor_side;
  event.price = price;
  event.qty = qty;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

void SendTopOfBook(SpoofingDetector& detector, Price bid, Price ask, Qty qty,
                   SeqNum seq, std::uint64_t ts) {
  detector.OnEvent(
      MakeBookTop(kSymbol, Side::kBuy, bid, qty, seq, ts));
  detector.OnEvent(
      MakeBookTop(kSymbol, Side::kSell, ask, qty, seq + 1, ts));
}

TEST(SpoofingDetectorTest, ClassicRepeatedBuySpoofTriggersAlert) {
  RecordingSink sink;
  SpoofingDetector detector(SpoofingConfig{}, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);

  // Episode 1: large buy -> bid rises -> sell fill -> rapid cancel.
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/1001, 10000,
                             /*qty=*/2000, /*seq=*/10, kBaseTs + 100 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 100, /*seq=*/11,
                               kBaseTs + 150 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/12, kBaseTs + 200 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/1001, 10000, 0,
                             /*seq=*/13, kBaseTs + 300 * kMs));

  EXPECT_EQ(detector.episode_count(), 1u);
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  // Episode 2: repeats within repeat_window_ns -> alert at min_repeat_count=2.
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10000, 100, /*seq=*/19,
                               kBaseTs + 900 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/1002, 10000,
                             /*qty=*/2500, /*seq=*/20,
                             kBaseTs + 1000 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10080, 100, /*seq=*/21,
                               kBaseTs + 1050 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 600, /*seq=*/22, kBaseTs + 1200 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/1002, 10000, 0,
                             /*seq=*/23, kBaseTs + 1300 * kMs));

  EXPECT_EQ(detector.episode_count(), 2u);
  EXPECT_EQ(detector.alert_count(), 1u);
  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts.front();
  EXPECT_EQ(alert.rule, RuleKind::kSpoofing);
  EXPECT_EQ(alert.severity, Severity::kHigh);
  EXPECT_EQ(alert.account_id, kSpoofer);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.ts_ns, kBaseTs + 1300 * kMs);
  EXPECT_EQ(alert.evidence_seq_start, 10u);
  EXPECT_EQ(alert.evidence_seq_end, 23u);
  EXPECT_GT(alert.score, 0.0);
  EXPECT_GT(std::string(alert.summary).size(), 0u);
}

TEST(SpoofingDetectorTest, SellSideSpoofTriggersAlert) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);

  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kSell, /*order_id=*/2001, 10001,
                             /*qty=*/3000, /*seq=*/10, kBaseTs + 100 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kSell, 9990, 100, /*seq=*/11,
                               kBaseTs + 150 * kMs));
  // Spoofer is the maker (buy fill for counterparty_id) while aggressor sells.
  detector.OnEvent(MakeTrade(77, kSpoofer, kSymbol, Side::kSell, 10000, 500,
                             /*seq=*/12, kBaseTs + 200 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kSell, /*order_id=*/2001, 10001, 0,
                             /*seq=*/13, kBaseTs + 300 * kMs));

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts.front();
  EXPECT_EQ(alert.rule, RuleKind::kSpoofing);
  EXPECT_EQ(alert.account_id, kSpoofer);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 10u);
  EXPECT_EQ(alert.evidence_seq_end, 13u);
  EXPECT_EQ(detector.episode_count(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(SpoofingDetectorTest, SmallMarketMakingQuotesZeroFalsePositives) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);

  SeqNum seq = 100;
  std::uint64_t ts = kBaseTs + 50 * kMs;
  for (int i = 0; i < 200; ++i) {
    const Side side = (i % 2 == 0) ? Side::kBuy : Side::kSell;
    const OrderId order_id = 3000 + static_cast<OrderId>(i);
    const Qty qty = (i % 3 == 0) ? 600 : 100;
    const Price price = side == Side::kBuy ? 10000 + i : 10001 - i;

    detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                               kSymbol, side, order_id, price, qty, seq++, ts));
    ts += 1 * kMs;
    detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10000 + i, 100, seq++,
                                 ts));
    ts += 1 * kMs;
    detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol,
                               side == Side::kBuy ? Side::kSell : Side::kBuy,
                               price, 100, seq++, ts));
    ts += 1 * kMs;
    detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                               kSymbol, side, order_id, price, 0, seq++, ts));
    ts += 1 * kMs;
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.episode_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(SpoofingDetectorTest, LargeOrderThresholdHonorsAverageTopBookQty) {
  RecordingSink sink;
  SpoofingDetector detector(SpoofingConfig{}, &sink);

  SendTopOfBook(detector, 10000, 10001, /*qty=*/1000, /*seq=*/1, kBaseTs);
  // multiplier * avg = 5 * 1000 = 5000; 4000 passes absolute min but not avg.
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/4001, 10000,
                             /*qty=*/4000, /*seq=*/10, kBaseTs + 100 * kMs));
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/4002, 10000,
                             /*qty=*/5000, /*seq=*/11, kBaseTs + 110 * kMs));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
}

TEST(SpoofingDetectorTest, SingleLargeCancelWithoutOppositeFillNoAlert) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/5001, 10000,
                             /*qty=*/2000, /*seq=*/10,
                             kBaseTs + 100 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 100, /*seq=*/11,
                               kBaseTs + 150 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/5001, 10000, 0,
                             /*seq=*/12, kBaseTs + 200 * kMs));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.episode_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(SpoofingDetectorTest, CancelLongAfterFillBeyondWindowNoAlert) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  config.cancel_after_trade_window_ns = 1'000'000'000ULL;  // 1s
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  const std::uint64_t fill_ts = kBaseTs + 200 * kMs;
  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/6001, 10000,
                             /*qty=*/2000, /*seq=*/10,
                             kBaseTs + 100 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 100, /*seq=*/11,
                               kBaseTs + 150 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/12, fill_ts));
  detector.OnEvent(MakeOrder(
      SurveillanceEventKind::kOrderCancel, kSpoofer, kSymbol, Side::kBuy,
      /*order_id=*/6001, 10000, 0, /*seq=*/13,
      fill_ts + config.cancel_after_trade_window_ns + 1));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.episode_count(), 0u);
}

TEST(SpoofingDetectorTest, MissingFavorableTopMoveNoAlert) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/7001, 10000,
                             /*qty=*/2000, /*seq=*/10,
                             kBaseTs + 100 * kMs));
  // Best bid does not rise above the placement snapshot.
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/11, kBaseTs + 200 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/7001, 10000, 0,
                             /*seq=*/12, kBaseTs + 300 * kMs));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.episode_count(), 0u);
}

TEST(SpoofingDetectorTest, GapClearsTaintedOrdersAndEpisodeState) {
  SpoofingConfig config;
  config.min_repeat_count = 2;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);

  // Qualify one episode before the gap (below min_repeat_count=2).
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/8001, 10000,
                             /*qty=*/2000, /*seq=*/10,
                             kBaseTs + 100 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 100, /*seq=*/11,
                               kBaseTs + 150 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/12, kBaseTs + 200 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/8001, 10000, 0,
                             /*seq=*/13, kBaseTs + 300 * kMs));
  EXPECT_EQ(detector.episode_count(), 1u);
  EXPECT_TRUE(sink.alerts.empty());

  // Large order that will be tainted by the gap.
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10000, 100, /*seq=*/19,
                               kBaseTs + 900 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/8002, 10000,
                             /*qty=*/2000, /*seq=*/20,
                             kBaseTs + 1000 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10060, 100, /*seq=*/21,
                               kBaseTs + 1050 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/22, kBaseTs + 1150 * kMs));
  EXPECT_EQ(detector.tracked_order_count(), 1u);

  SurveillanceEvent gap{};
  gap.event_kind = SurveillanceEventKind::kGap;
  gap.seq_no = 23;
  gap.seq_end = 25;
  gap.account_id = 0;
  gap.event_ts_ns = kBaseTs + 1200 * kMs;
  detector.OnEvent(gap);

  EXPECT_EQ(detector.tracked_order_count(), 0u);
  EXPECT_EQ(detector.tracked_symbol_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.episode_count(), 0u);

  // Ghost cancel after gap must not alert.
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/8002, 10000, 0,
                             /*seq=*/26, kBaseTs + 1300 * kMs));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);

  // Episode window was reset too: a fresh episode is only count 1 of 2.
  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/30,
                kBaseTs + 2000 * kMs);
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/8003, 10000,
                             /*qty=*/2000, /*seq=*/40,
                             kBaseTs + 2100 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10070, 100, /*seq=*/41,
                               kBaseTs + 2150 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/42, kBaseTs + 2200 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/8003, 10000, 0,
                             /*seq=*/43, kBaseTs + 2300 * kMs));
  EXPECT_EQ(detector.episode_count(), 1u);
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(SpoofingDetectorTest, BoundedLruCapsRespected) {
  SpoofingConfig config;
  config.min_large_order_qty = 1;
  config.large_order_qty_multiplier = 1.0;
  config.min_repeat_count = 1;
  config.max_tracked_orders = 10;
  config.max_tracked_symbols = 5;
  config.max_tracked_accounts = 7;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  constexpr std::uint32_t kSymbolCount = 50;
  constexpr std::uint32_t kOrderCount = 50;
  constexpr std::uint32_t kAccountCount = 100;

  for (std::uint32_t i = 0; i < kSymbolCount; ++i) {
    detector.OnEvent(MakeBookTop(i, Side::kBuy, 1000 + static_cast<Price>(i),
                                 /*qty=*/1, /*seq=*/i + 1,
                                 kBaseTs + i));
  }
  EXPECT_EQ(detector.tracked_symbol_count(), config.max_tracked_symbols);

  for (std::uint32_t i = 0; i < kOrderCount; ++i) {
    detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew,
                               /*account=*/1, /*symbol=*/0, Side::kBuy,
                               /*order_id=*/10000 + i, 1000, /*qty=*/10,
                               /*seq=*/1000 + i,
                               kBaseTs + 1000 + i));
  }
  EXPECT_EQ(detector.tracked_order_count(), config.max_tracked_orders);

  for (std::uint32_t i = 0; i < kAccountCount; ++i) {
    detector.OnEvent(MakeTrade(
        /*aggressor=*/1000 + i, /*maker=*/1000 + i + 100000, /*symbol=*/0,
        Side::kBuy, 1000, /*qty=*/10, /*seq=*/2000 + i, kBaseTs + 2000 + i));
  }
  EXPECT_EQ(detector.tracked_account_count(), config.max_tracked_accounts);
}

TEST(SpoofingDetectorTest, InvalidBookTopDoesNotFabricateFavorableMove) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  // Invalid quotes for an unseen symbol must not allocate book state.
  detector.OnEvent(MakeBookTop(99, Side::kBuy, 0, 100, /*seq=*/1, kBaseTs));
  detector.OnEvent(MakeBookTop(99, Side::kBuy, 10000, 0, /*seq=*/2, kBaseTs));
  EXPECT_EQ(detector.tracked_symbol_count(), 0u);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/10, kBaseTs);
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9001, 10000,
                             /*qty=*/2000, /*seq=*/11, kBaseTs + 100 * kMs));
  // Price <= 0 and qty <= 0 must not update best bid or EWMA.
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 0, 100, /*seq=*/12,
                               kBaseTs + 120 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 0, /*seq=*/13,
                               kBaseTs + 130 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/14, kBaseTs + 150 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9001, 10000, 0,
                             /*seq=*/15, kBaseTs + 200 * kMs));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.episode_count(), 0u);
}

TEST(SpoofingDetectorTest, ZeroAccountIdsNotInsertedIntoAccounts) {
  RecordingSink sink;
  SpoofingDetector detector(SpoofingConfig{}, &sink);

  detector.OnEvent(MakeTrade(0, 0, kSymbol, Side::kBuy, 10000, 10,
                             /*seq=*/1, kBaseTs));
  EXPECT_EQ(detector.tracked_account_count(), 0u);

  detector.OnEvent(MakeTrade(0, kCounterparty, kSymbol, Side::kBuy, 10000, 10,
                             /*seq=*/2, kBaseTs + 1));
  EXPECT_EQ(detector.tracked_account_count(), 1u);

  detector.OnEvent(MakeTrade(kSpoofer, 0, kSymbol, Side::kBuy, 10000, 10,
                             /*seq=*/3, kBaseTs + 2));
  EXPECT_EQ(detector.tracked_account_count(), 2u);
}

TEST(SpoofingDetectorTest, GapPreservesAlertIdMonotonicityAndCount) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9101, 10000,
                             /*qty=*/2000, /*seq=*/10, kBaseTs + 100 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 100, /*seq=*/11,
                               kBaseTs + 150 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/12, kBaseTs + 200 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9101, 10000, 0,
                             /*seq=*/13, kBaseTs + 300 * kMs));
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].alert_id, 0u);
  EXPECT_EQ(detector.alert_count(), 1u);

  SurveillanceEvent gap{};
  gap.event_kind = SurveillanceEventKind::kGap;
  gap.seq_no = 14;
  gap.seq_end = 16;
  gap.event_ts_ns = kBaseTs + 400 * kMs;
  detector.OnEvent(gap);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/20,
                kBaseTs + 500 * kMs);
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9102, 10000,
                             /*qty=*/2000, /*seq=*/30,
                             kBaseTs + 600 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10060, 100, /*seq=*/31,
                               kBaseTs + 650 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/32, kBaseTs + 700 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9102, 10000, 0,
                             /*seq=*/33, kBaseTs + 800 * kMs));

  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(detector.alert_count(), 2u);
  EXPECT_EQ(sink.alerts[1].alert_id, 1u);
}

TEST(SpoofingDetectorTest, OrderNewBeforeBookTopNoFalsePositive) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  config.require_favorable_top_move = true;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9201, 10000,
                             /*qty=*/2000, /*seq=*/10, kBaseTs + 100 * kMs));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 100, /*seq=*/11,
                               kBaseTs + 150 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/12, kBaseTs + 200 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9201, 10000, 0,
                             /*seq=*/13, kBaseTs + 300 * kMs));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.episode_count(), 0u);

  // No book top at all after placement also yields no alert.
  RecordingSink sink2;
  SpoofingDetector detector2(config, &sink2);
  detector2.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                              kSymbol, Side::kBuy, /*order_id=*/9202, 10050,
                              /*qty=*/2000, /*seq=*/20,
                              kBaseTs + 400 * kMs));
  detector2.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                              10050, 500, /*seq=*/21, kBaseTs + 450 * kMs));
  detector2.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                              kSymbol, Side::kBuy, /*order_id=*/9202, 10050,
                              0, /*seq=*/22, kBaseTs + 500 * kMs));
  EXPECT_TRUE(sink2.alerts.empty());
  EXPECT_EQ(detector2.episode_count(), 0u);
}

TEST(SpoofingDetectorTest, OutOfOrderTradeAndCancelTimestampsNoAlertOrUnderflow) {
  SpoofingConfig config;
  config.min_repeat_count = 1;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);

  // Trade timestamped before order submission.
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9301, 10000,
                             /*qty=*/2000, /*seq=*/10, kBaseTs + 100 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 100, /*seq=*/11,
                               kBaseTs + 150 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/12, kBaseTs + 50 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9301, 10000, 0,
                             /*seq=*/13, kBaseTs + 300 * kMs));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.episode_count(), 0u);

  // Cancel timestamped before the fill timestamp (would underflow).
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9302, 10000,
                             /*qty=*/2000, /*seq=*/20,
                             kBaseTs + 400 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10060, 100, /*seq=*/21,
                               kBaseTs + 450 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/22, kBaseTs + 600 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9302, 10000, 0,
                             /*seq=*/23, kBaseTs + 500 * kMs));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.episode_count(), 0u);
}

TEST(SpoofingDetectorTest, LifoOverlappingCancelsReportEarliestPlacementSeq) {
  SpoofingConfig config;
  config.min_repeat_count = 2;
  RecordingSink sink;
  SpoofingDetector detector(config, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9401, 10000,
                             /*qty=*/2000, /*seq=*/10,
                             kBaseTs + 100 * kMs));
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9402, 10000,
                             /*qty=*/2000, /*seq=*/20,
                             kBaseTs + 120 * kMs));
  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10050, 100, /*seq=*/21,
                               kBaseTs + 150 * kMs));
  detector.OnEvent(MakeTrade(kSpoofer, kCounterparty, kSymbol, Side::kSell,
                             10000, 500, /*seq=*/22, kBaseTs + 200 * kMs));
  // LIFO: cancel the younger order first, then the older one.
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9402, 10000, 0,
                             /*seq=*/30, kBaseTs + 300 * kMs));
  EXPECT_TRUE(sink.alerts.empty());
  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderCancel, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9401, 10000, 0,
                             /*seq=*/31, kBaseTs + 350 * kMs));

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts.front().evidence_seq_start, 10u);
  EXPECT_EQ(sink.alerts.front().evidence_seq_end, 31u);
}

TEST(SpoofingDetectorTest, NonLimitOrdersIgnored) {
  RecordingSink sink;
  SpoofingDetector detector(SpoofingConfig{}, &sink);

  SendTopOfBook(detector, 10000, 10001, 100, /*seq=*/1, kBaseTs);

  SurveillanceEvent ioc = MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                                    kSymbol, Side::kBuy, /*order_id=*/9501,
                                    10000, /*qty=*/2000, /*seq=*/10,
                                    kBaseTs + 100 * kMs);
  ioc.order_type = trading::OrderType::kIOC;
  detector.OnEvent(ioc);
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  SurveillanceEvent market = MakeOrder(
      SurveillanceEventKind::kOrderNew, kSpoofer, kSymbol, Side::kBuy,
      /*order_id=*/9502, 10000, /*qty=*/2000, /*seq=*/11,
      kBaseTs + 110 * kMs);
  market.order_type = trading::OrderType::kMarket;
  detector.OnEvent(market);
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  detector.OnEvent(MakeOrder(SurveillanceEventKind::kOrderNew, kSpoofer,
                             kSymbol, Side::kBuy, /*order_id=*/9503, 10000,
                             /*qty=*/2000, /*seq=*/12,
                             kBaseTs + 120 * kMs));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
}

}  // namespace
