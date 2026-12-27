#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <random>
#include <vector>

#include "surveillance/detectors/wash_trade_detector.h"
#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertEvent;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;
using surveillance::WashTradeConfig;
using surveillance::WashTradeDetector;
using trading::AccountId;
using trading::Qty;
using trading::SeqNum;
using trading::Side;
using trading::SymbolId;

constexpr SymbolId kSymbol = 1;
constexpr std::uint64_t kBaseTs = 1'000'000'000ULL;
constexpr std::uint64_t kMs = 1'000'000ULL;
constexpr std::uint64_t kSec = 1'000'000'000ULL;

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
  std::vector<AlertEvent> alerts;
};

SurveillanceEvent MakeTrade(AccountId aggressor, AccountId maker,
                            SymbolId symbol, Qty qty, SeqNum seq,
                            std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kTrade;
  event.account_id = aggressor;
  event.counterparty_id = maker;
  event.symbol_id = symbol;
  event.side = Side::kBuy;
  event.price = 100;
  event.qty = qty;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

void FeedPingPong(WashTradeDetector& detector, AccountId a, AccountId b,
                  Qty qty_each, SeqNum start_seq, std::uint64_t start_ts) {
  SeqNum seq = start_seq;
  std::uint64_t ts = start_ts;
  for (int i = 0; i < 4; ++i) {
    const AccountId aggressor = (i % 2 == 0) ? a : b;
    const AccountId maker = (i % 2 == 0) ? b : a;
    detector.OnEvent(MakeTrade(aggressor, maker, kSymbol, qty_each, seq, ts));
    ++seq;
    ts += kSec;
  }
}

TEST(WashTradeDetectorTest, SelfTradeEmitsWashTradeAlert) {
  RecordingSink sink;
  WashTradeDetector detector(WashTradeConfig{}, &sink);

  detector.OnEvent(MakeTrade(/*aggressor=*/7, /*maker=*/7, kSymbol, 50,
                             /*seq=*/42, kBaseTs));

  ASSERT_EQ(detector.alert_count(), 1u);
  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.rule, RuleKind::kWashTrade);
  EXPECT_EQ(alert.severity, Severity::kHigh);
  EXPECT_EQ(alert.account_id, 7u);
  EXPECT_EQ(alert.counterparty_id, 7u);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 42u);
  EXPECT_EQ(alert.evidence_seq_end, 42u);
  EXPECT_EQ(alert.alert_id, 0u);
  EXPECT_GT(alert.score, 0.0);
}

TEST(WashTradeDetectorTest, SelfTradeRespectsMinSelfTrades) {
  WashTradeConfig config;
  config.min_self_trades = 2;
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  detector.OnEvent(MakeTrade(7, 7, kSymbol, 50, /*seq=*/1, kBaseTs));
  EXPECT_EQ(detector.alert_count(), 0u);
  detector.OnEvent(MakeTrade(7, 7, kSymbol, 50, /*seq=*/5, kBaseTs + kMs));
  ASSERT_EQ(detector.alert_count(), 1u);
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_start, 1u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_end, 5u);
}

TEST(WashTradeDetectorTest, CanonicalCyclicPairEmitsWashTradeAlert) {
  RecordingSink sink;
  WashTradeDetector detector(WashTradeConfig{}, &sink);

  // A > B so canonical pair is {B=100, A=200}.
  constexpr AccountId kA = 200;
  constexpr AccountId kB = 100;
  FeedPingPong(detector, kA, kB, /*qty_each=*/50, /*start_seq=*/1, kBaseTs);

  ASSERT_EQ(detector.alert_count(), 1u);
  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.rule, RuleKind::kWashTrade);
  EXPECT_EQ(alert.account_id, kB);
  EXPECT_EQ(alert.counterparty_id, kA);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.severity, Severity::kHigh);
  EXPECT_EQ(alert.evidence_seq_start, 1u);
  EXPECT_EQ(alert.evidence_seq_end, 4u);
}

TEST(WashTradeDetectorTest, RelatedGroupHasHigherSeverityAndScore) {
  constexpr AccountId kA = 300;
  constexpr AccountId kB = 200;

  RecordingSink unrelated_sink;
  WashTradeDetector unrelated(WashTradeConfig{}, &unrelated_sink);
  FeedPingPong(unrelated, kA, kB, 50, 1, kBaseTs);
  ASSERT_EQ(unrelated_sink.alerts.size(), 1u);

  RecordingSink related_sink;
  WashTradeDetector related(WashTradeConfig{}, &related_sink);
  related.SetAccountGroup(kA, /*group_id=*/55);
  related.SetAccountGroup(kB, /*group_id=*/55);
  ASSERT_TRUE(related.AreRelatedAccounts(kA, kB));
  FeedPingPong(related, kA, kB, 50, 1, kBaseTs);
  ASSERT_EQ(related_sink.alerts.size(), 1u);

  const AlertEvent& unrelated_alert = unrelated_sink.alerts[0];
  const AlertEvent& related_alert = related_sink.alerts[0];
  EXPECT_EQ(unrelated_alert.severity, Severity::kHigh);
  EXPECT_EQ(related_alert.severity, Severity::kCritical);
  EXPECT_GT(related_alert.score, unrelated_alert.score);
}

TEST(WashTradeDetectorTest, RequireRelatedGroupFiltersUnrelatedPairs) {
  constexpr AccountId kA = 300;
  constexpr AccountId kB = 200;

  WashTradeConfig config;
  config.require_related_group_for_pair = true;

  RecordingSink unrelated_sink;
  WashTradeDetector unrelated_detector(config, &unrelated_sink);
  FeedPingPong(unrelated_detector, kA, kB, 50, 1, kBaseTs);
  EXPECT_EQ(unrelated_detector.alert_count(), 0u);
  EXPECT_TRUE(unrelated_sink.alerts.empty());

  RecordingSink related_sink;
  WashTradeDetector related_detector(config, &related_sink);
  related_detector.SetAccountGroup(kA, 9);
  related_detector.SetAccountGroup(kB, 9);
  FeedPingPong(related_detector, kA, kB, 50, 1, kBaseTs);
  ASSERT_EQ(related_detector.alert_count(), 1u);
  ASSERT_EQ(related_sink.alerts.size(), 1u);
  EXPECT_EQ(related_sink.alerts[0].severity, Severity::kCritical);
}

TEST(WashTradeDetectorTest, ClearAccountGroupUngroupsAccounts) {
  WashTradeDetector detector;
  detector.SetAccountGroup(10, 5);
  detector.SetAccountGroup(20, 5);
  detector.SetAccountGroup(30, 5);
  EXPECT_TRUE(detector.AreRelatedAccounts(10, 20));
  detector.SetAccountGroup(20, 0);
  EXPECT_FALSE(detector.AreRelatedAccounts(10, 20));
  EXPECT_TRUE(detector.AreRelatedAccounts(10, 30));
  detector.ClearAccountGroups();
  EXPECT_FALSE(detector.AreRelatedAccounts(10, 30));
  EXPECT_FALSE(detector.AreRelatedAccounts(0, 10));
}

TEST(WashTradeDetectorTest, OneWayTradingProducesNoFalsePositives) {
  RecordingSink sink;
  WashTradeDetector detector(WashTradeConfig{}, &sink);

  for (int i = 0; i < 20; ++i) {
    detector.OnEvent(MakeTrade(/*aggressor=*/10, /*maker=*/20, kSymbol, 50,
                               static_cast<SeqNum>(i + 1),
                               kBaseTs + static_cast<std::uint64_t>(i) * kMs));
  }

  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());
}

TEST(WashTradeDetectorTest, RandomUnrelatedTradingProducesNoFalsePositives) {
  RecordingSink sink;
  WashTradeDetector detector(WashTradeConfig{}, &sink);

  std::mt19937_64 rng(0xC0FFEEULL);
  constexpr std::uint64_t kAccountSpan = 5000;
  for (int i = 0; i < 4000; ++i) {
    AccountId a = rng() % kAccountSpan + 1;
    AccountId b = rng() % kAccountSpan + 1;
    if (a == b) {
      b = b % kAccountSpan + 1;
    }
    const SymbolId symbol = static_cast<SymbolId>(rng() % 16 + 1);
    const Qty qty = static_cast<Qty>(rng() % 100 + 1);
    const AccountId aggressor = (rng() & 1ULL) == 0 ? a : b;
    const AccountId maker = aggressor == a ? b : a;
    detector.OnEvent(
        MakeTrade(aggressor, maker, symbol, qty,
                  static_cast<SeqNum>(i + 1),
                  kBaseTs + static_cast<std::uint64_t>(i) * (10 * kMs)));
  }

  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());
}

TEST(WashTradeDetectorTest, ExpiredTradesRollOutOfDirectionalSums) {
  WashTradeConfig config;
  config.window_ns = kSec;
  config.min_mutual_trades = 1;
  config.min_mutual_qty = 100;
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  constexpr AccountId kA = 10;
  constexpr AccountId kB = 20;

  // Only A->B in window: zero bidirectionality.
  detector.OnEvent(MakeTrade(kA, kB, kSymbol, 100, /*seq=*/1, kBaseTs));
  EXPECT_EQ(detector.alert_count(), 0u);

  // B->A arrives after A->B has expired. If the stale A->B quantity lingered,
  // total_qty would be 200 and bidir=0.5, falsely alerting.
  detector.OnEvent(
      MakeTrade(kB, kA, kSymbol, 100, /*seq=*/2, kBaseTs + 1500 * kMs));
  EXPECT_EQ(detector.alert_count(), 0u);

  // Fresh A->B within the window of the B->A trade triggers bidirectionality.
  detector.OnEvent(
      MakeTrade(kA, kB, kSymbol, 100, /*seq=*/3, kBaseTs + 2000 * kMs));
  ASSERT_EQ(detector.alert_count(), 1u);
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_start, 2u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_end, 3u);
}

TEST(WashTradeDetectorTest, GapClearsTaintedStatePreservingIdsAndGroups) {
  constexpr AccountId kA = 1000;
  constexpr AccountId kB = 2000;
  RecordingSink sink;
  WashTradeDetector detector(WashTradeConfig{}, &sink);
  detector.SetAccountGroup(kA, /*group_id=*/77);
  detector.SetAccountGroup(kB, /*group_id=*/77);

  detector.OnEvent(MakeTrade(/*aggressor=*/5, /*maker=*/5, kSymbol, 50,
                             /*seq=*/1, kBaseTs));
  ASSERT_EQ(detector.alert_count(), 1u);
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].alert_id, 0u);
  EXPECT_GT(detector.pair_count(), 0u);
  EXPECT_GT(detector.symbol_count(), 0u);

  SurveillanceEvent gap{};
  gap.event_kind = SurveillanceEventKind::kGap;
  gap.seq_no = 2;
  gap.seq_end = 9;
  gap.event_ts_ns = kBaseTs + kSec;
  detector.OnEvent(gap);

  EXPECT_EQ(detector.pair_count(), 0u);
  EXPECT_EQ(detector.symbol_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);
  EXPECT_TRUE(detector.AreRelatedAccounts(kA, kB));

  FeedPingPong(detector, kA, kB, 50, /*start_seq=*/10,
               kBaseTs + 2 * kSec);
  ASSERT_EQ(detector.alert_count(), 2u);
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].alert_id, 1u);
  EXPECT_EQ(sink.alerts[1].severity, Severity::kCritical);
}

TEST(WashTradeDetectorTest, ResetClearsCountersAndGroups) {
  RecordingSink sink;
  WashTradeDetector detector(WashTradeConfig{}, &sink);
  detector.SetAccountGroup(10, 3);
  detector.SetAccountGroup(30, 3);
  detector.OnEvent(MakeTrade(5, 5, kSymbol, 50, /*seq=*/1, kBaseTs));
  ASSERT_EQ(detector.alert_count(), 1u);

  detector.Reset();

  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.pair_count(), 0u);
  EXPECT_EQ(detector.symbol_count(), 0u);
  EXPECT_FALSE(detector.AreRelatedAccounts(10, 30));
  detector.SetAccountGroup(10, 3);
  detector.SetAccountGroup(30, 3);
  EXPECT_TRUE(detector.AreRelatedAccounts(10, 30));

  detector.OnEvent(MakeTrade(5, 5, kSymbol, 50, /*seq=*/2, kBaseTs + kMs));
  ASSERT_EQ(detector.alert_count(), 1u);
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].alert_id, 0u);
}

TEST(WashTradeDetectorTest, InvalidAccountsAndQtyAreIgnored) {
  RecordingSink sink;
  WashTradeDetector detector(WashTradeConfig{}, &sink);

  detector.OnEvent(MakeTrade(10, 20, kSymbol, /*qty=*/0, 1, kBaseTs));
  detector.OnEvent(MakeTrade(10, 20, kSymbol, /*qty=*/-50, 2, kBaseTs));
  detector.OnEvent(MakeTrade(/*aggressor=*/0, 20, kSymbol, 100, 3, kBaseTs));
  detector.OnEvent(MakeTrade(/*aggressor=*/0, 0, kSymbol, 100, 4, kBaseTs));
  detector.OnEvent(MakeTrade(10, /*maker=*/0, kSymbol, 100, 5, kBaseTs));
  detector.OnEvent(MakeTrade(10, 10, kSymbol, /*qty=*/0, 6, kBaseTs));

  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.pair_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());

  // A valid self trade still alerts afterward.
  detector.OnEvent(MakeTrade(10, 10, kSymbol, 10, 7, kBaseTs + kMs));
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(WashTradeDetectorTest, GlobalLruCapBoundsPairCardinality) {
  WashTradeConfig config;
  config.max_account_pairs = 16;
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  for (std::uint64_t i = 1; i <= 100; ++i) {
    detector.OnEvent(MakeTrade(/*aggressor=*/i, /*maker=*/1000 + i, kSymbol, 10,
                               static_cast<SeqNum>(i),
                               kBaseTs + i * kMs));
  }

  EXPECT_LE(detector.pair_count(), 16u);
  EXPECT_EQ(detector.pair_count(), 16u);
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(WashTradeDetectorTest, MinVolumeShareFiltersLowSharePairs) {
  WashTradeConfig config;
  config.min_volume_share = 0.5;

  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  // Large unrelated volume on the same symbol dilutes the pair's share.
  for (int i = 0; i < 4; ++i) {
    detector.OnEvent(MakeTrade(/*aggressor=*/900, /*maker=*/901, kSymbol, 500,
                               static_cast<SeqNum>(i + 1),
                               kBaseTs + static_cast<std::uint64_t>(i) * kMs));
  }
  FeedPingPong(detector, /*a=*/300, /*b=*/200, /*qty_each=*/50,
               /*start_seq=*/10, kBaseTs + 10 * kMs);
  EXPECT_EQ(detector.alert_count(), 0u);

  // With no dilution the pair's share is 1.0 and it alerts.
  RecordingSink clean_sink;
  WashTradeDetector clean_detector(config, &clean_sink);
  FeedPingPong(clean_detector, 300, 200, 50, 1, kBaseTs);
  EXPECT_EQ(clean_detector.alert_count(), 1u);
}

TEST(WashTradeDetectorTest, LateSelfTradeDoesNotEmitSpuriousAlertOrCorruptEvidence) {
  WashTradeConfig config;
  config.window_ns = 10 * kSec;
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  detector.OnEvent(
      MakeTrade(7, 7, kSymbol, 50, /*seq=*/1, kBaseTs + 20 * kSec));
  ASSERT_EQ(detector.alert_count(), 1u);

  // 15s behind the watermark (> 10s window): dropped without alerting.
  detector.OnEvent(
      MakeTrade(7, 7, kSymbol, 50, /*seq=*/2, kBaseTs + 5 * kSec));
  EXPECT_EQ(detector.alert_count(), 1u);
  EXPECT_EQ(sink.alerts.size(), 1u);

  detector.OnEvent(
      MakeTrade(7, 7, kSymbol, 50, /*seq=*/3, kBaseTs + 21 * kSec));
  ASSERT_EQ(detector.alert_count(), 2u);
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_start, 1u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_end, 3u);
}

TEST(WashTradeDetectorTest, LatePairTradeDoesNotEmitSpuriousAlert) {
  WashTradeConfig config;
  config.window_ns = 10 * kSec;
  config.min_mutual_trades = 2;
  config.min_mutual_qty = 100;
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  detector.OnEvent(
      MakeTrade(100, 200, kSymbol, 100, /*seq=*/1, kBaseTs + 20 * kSec));
  detector.OnEvent(
      MakeTrade(200, 100, kSymbol, 100, /*seq=*/2, kBaseTs + 21 * kSec));
  ASSERT_EQ(detector.alert_count(), 1u);

  // Late trade 15s behind the watermark (> 10s window): dropped.
  detector.OnEvent(
      MakeTrade(100, 200, kSymbol, 100, /*seq=*/3, kBaseTs + 5 * kSec));
  EXPECT_EQ(detector.alert_count(), 1u);
  EXPECT_EQ(sink.alerts.size(), 1u);

  detector.OnEvent(
      MakeTrade(100, 200, kSymbol, 100, /*seq=*/4, kBaseTs + 22 * kSec));
  ASSERT_EQ(detector.alert_count(), 2u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_start, 1u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_end, 4u);
}

TEST(WashTradeDetectorTest, CapRejectedTradeDoesNotEmitSpuriousAlert) {
  WashTradeConfig config;
  config.max_events_per_window = 2;
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  detector.OnEvent(
      MakeTrade(7, 7, kSymbol, 50, /*seq=*/1, kBaseTs + 10 * kSec));
  detector.OnEvent(
      MakeTrade(7, 7, kSymbol, 50, /*seq=*/2, kBaseTs + 20 * kSec));
  ASSERT_EQ(detector.alert_count(), 2u);

  // Window is at cap and this trade is older than the oldest retained entry.
  detector.OnEvent(
      MakeTrade(7, 7, kSymbol, 50, /*seq=*/3, kBaseTs + 5 * kSec));
  EXPECT_EQ(detector.alert_count(), 2u);
  EXPECT_EQ(sink.alerts.size(), 2u);

  // A fresh trade is accepted and its evidence excludes the rejected seq 3.
  detector.OnEvent(
      MakeTrade(7, 7, kSymbol, 50, /*seq=*/4, kBaseTs + 21 * kSec));
  ASSERT_EQ(detector.alert_count(), 3u);
  EXPECT_EQ(sink.alerts[2].evidence_seq_start, 2u);
  EXPECT_EQ(sink.alerts[2].evidence_seq_end, 4u);
}

TEST(WashTradeDetectorTest, CrossSymbolBidirectionalityDoesNotTrigger) {
  WashTradeConfig config;
  config.min_mutual_trades = 2;
  config.min_mutual_qty = 100;
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  constexpr AccountId kA = 200;
  constexpr AccountId kB = 100;
  constexpr SymbolId kSymbol1 = 1;
  constexpr SymbolId kSymbol2 = 2;

  detector.OnEvent(MakeTrade(kA, kB, kSymbol1, 100, /*seq=*/1, kBaseTs));
  detector.OnEvent(MakeTrade(kB, kA, kSymbol2, 100, /*seq=*/2, kBaseTs + kMs));

  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());
}

TEST(WashTradeDetectorTest,
     MinVolumeShareTracksActiveSymbolBeyondPairEventCap) {
  WashTradeConfig config;
  config.min_volume_share = 0.35;
  config.max_events_per_window = 128;
  config.max_symbol_events_per_window = 1024;
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  // 200 noise trades * qty 10 = 2000 symbol volume, exceeding the pair
  // max_events_per_window cap. All must count toward symbol volume.
  for (int i = 0; i < 200; ++i) {
    detector.OnEvent(MakeTrade(/*aggressor=*/900, /*maker=*/901, kSymbol, 10,
                               static_cast<SeqNum>(i + 1),
                               kBaseTs + static_cast<std::uint64_t>(i) * kMs));
  }
  // Ping-pong pair qty 200 x 4 = 800. True share is 800 / (2000 + 800) ~= 0.286
  // < 0.35, so the pair must be filtered.
  FeedPingPong(detector, /*a=*/300, /*b=*/200, /*qty_each=*/200,
               /*start_seq=*/1000, kBaseTs + 1000 * kMs);

  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());
}

TEST(WashTradeDetectorTest, MinVolumeShareNaNConfigFailsClosed) {
  WashTradeConfig config;
  config.min_volume_share = std::numeric_limits<double>::quiet_NaN();
  RecordingSink sink;
  WashTradeDetector detector(config, &sink);

  FeedPingPong(detector, /*a=*/300, /*b=*/200, /*qty_each=*/50,
               /*start_seq=*/1, kBaseTs);

  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());
}

}  // namespace
