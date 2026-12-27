#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "surveillance/detectors/momentum_detector.h"
#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertEvent;
using surveillance::ISurveillanceSink;
using surveillance::MomentumIgnitionConfig;
using surveillance::MomentumIgnitionDetector;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;
using trading::AccountId;
using trading::Price;
using trading::Qty;
using trading::SeqNum;
using trading::Side;
using trading::SymbolId;

constexpr AccountId kPump = 42;
constexpr AccountId kMaker = 9001;
constexpr SymbolId kSymbol = 7;
constexpr std::uint64_t kBaseTs = 1'000'000'000ULL;
constexpr std::uint64_t kSec = 1'000'000'000ULL;

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
  std::vector<AlertEvent> alerts;
};

SurveillanceEvent MakeTrade(AccountId aggressor, AccountId counterparty,
                            SymbolId symbol, Side aggressor_side, Price price,
                            Qty qty, SeqNum seq, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kTrade;
  event.account_id = aggressor;
  event.counterparty_id = counterparty;
  event.symbol_id = symbol;
  event.side = aggressor_side;
  event.price = price;
  event.qty = qty;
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

// Aggressive buys lifting price from 10000 to 10300 (+300 bps), 1000 qty.
void FeedUpwardPump(MomentumIgnitionDetector& detector, AccountId account,
                    SeqNum& seq, std::uint64_t base_ts) {
  detector.OnEvent(MakeTrade(account, kMaker, kSymbol, Side::kBuy, 10000, 300,
                             ++seq, base_ts));
  detector.OnEvent(MakeTrade(account, kMaker, kSymbol, Side::kBuy, 10150, 300,
                             ++seq, base_ts + kSec));
  detector.OnEvent(MakeTrade(account, kMaker, kSymbol, Side::kBuy, 10300, 400,
                             ++seq, base_ts + 2 * kSec));
}

TEST(MomentumDetectorTest, UpwardPumpThenReversalTriggersAlert) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  FeedUpwardPump(detector, kPump, seq, kBaseTs);

  ASSERT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 2u);
  EXPECT_EQ(detector.tracked_symbol_count(), 1u);

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 500,
                             ++seq, kBaseTs + 3 * kSec));

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.alert_id, 0u);
  EXPECT_EQ(alert.ts_ns, kBaseTs + 3 * kSec);
  EXPECT_EQ(alert.rule, RuleKind::kMomentumIgnition);
  EXPECT_EQ(alert.severity, Severity::kCritical);
  EXPECT_EQ(alert.account_id, kPump);
  EXPECT_EQ(alert.counterparty_id, 0u);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 1u);
  EXPECT_EQ(alert.evidence_seq_end, 4u);
  EXPECT_GT(alert.score, 0.0);
  EXPECT_GT(std::string(alert.summary).size(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(MomentumDetectorTest, DownwardDumpThenCoverTriggersAlert) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10000, 300,
                             ++seq, kBaseTs));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 9850, 300,
                             ++seq, kBaseTs + kSec));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 9700, 400,
                             ++seq, kBaseTs + 2 * kSec));
  ASSERT_TRUE(sink.alerts.empty());

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 9700, 500,
                             ++seq, kBaseTs + 3 * kSec));

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.rule, RuleKind::kMomentumIgnition);
  EXPECT_EQ(alert.severity, Severity::kCritical);
  EXPECT_EQ(alert.account_id, kPump);
  EXPECT_EQ(alert.counterparty_id, 0u);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 1u);
  EXPECT_EQ(alert.evidence_seq_end, 4u);
  EXPECT_GT(std::string(alert.summary).size(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(MomentumDetectorTest, SlowOneSidedAccumulationProducesNoAlerts) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;

  // Build +3% over 100s with large buys and never reverse the position.
  for (std::uint64_t i = 0; i < 11; ++i) {
    const Price price = 10000 + static_cast<Price>(i) * 30;
    detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, price, 600,
                               ++seq, kBaseTs + i * 10 * kSec));
  }
  // Continue one-sided buying beyond the reversal window as well.
  for (std::uint64_t i = 0; i < 5; ++i) {
    detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10300, 600,
                               ++seq, kBaseTs + (20 + i * 30) * kSec));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(MomentumDetectorTest, SmallPriceMoveThenReversalProducesNoAlerts) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10000, 600,
                             ++seq, kBaseTs));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10050, 600,
                             ++seq, kBaseTs + kSec));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10050, 1200,
                             ++seq, kBaseTs + 2 * kSec));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(MomentumDetectorTest, SmallReversalProducesNoAlerts) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  FeedUpwardPump(detector, kPump, seq, kBaseTs);

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 400,
                             ++seq, kBaseTs + 3 * kSec));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 50,
                             ++seq, kBaseTs + 4 * kSec));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(MomentumDetectorTest, ReversalAfterWindowProducesNoAlerts) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  FeedUpwardPump(detector, kPump, seq, kBaseTs);

  // Peak/qualification occurred at kBaseTs + 2s; add 60s + 1ns.
  const std::uint64_t reversal_ts =
      kBaseTs + 2 * kSec + 60'000'000'000ULL + 1;
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 1000,
                             ++seq, reversal_ts));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(MomentumDetectorTest, TrailingUnwindFillsDoNotDuplicateAlerts) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  FeedUpwardPump(detector, kPump, seq, kBaseTs);

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 500,
                             ++seq, kBaseTs + 3 * kSec));
  ASSERT_EQ(sink.alerts.size(), 1u);

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 250,
                             ++seq, kBaseTs + 4 * kSec));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10250, 250,
                             ++seq, kBaseTs + 5 * kSec));

  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(MomentumDetectorTest, GapClearsTaintedStateAndPreservesAlertIdMonotonicity) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  FeedUpwardPump(detector, kPump, seq, kBaseTs);
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 500,
                             ++seq, kBaseTs + 3 * kSec));
  ASSERT_EQ(sink.alerts.size(), 1u);
  ASSERT_EQ(detector.alert_count(), 1u);

  detector.OnEvent(MakeGap(seq, kBaseTs + 4 * kSec));

  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.tracked_symbol_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);

  SeqNum second_seq = 100;
  const std::uint64_t second_base = kBaseTs + 10 * kSec;
  FeedUpwardPump(detector, kPump, second_seq, second_base);
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 500,
                             ++second_seq, second_base + 3 * kSec));

  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].alert_id, 1u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_start, 101u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_end, 104u);
  EXPECT_EQ(detector.alert_count(), 2u);

  detector.Reset();
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.tracked_symbol_count(), 0u);
}

TEST(MomentumDetectorTest, InvalidInputsAndExtremeTimestampsHandledSafely) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;

  // Invalid qty/price must be ignored without creating symbol state.
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10000, 0,
                             ++seq, kBaseTs));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 0, 100,
                             ++seq, kBaseTs));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, -5, -5,
                             ++seq, kBaseTs));
  EXPECT_EQ(detector.tracked_symbol_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 0u);

  // Zero account_id is safely skipped while symbol tracking still works.
  detector.OnEvent(
      MakeTrade(0, 0, kSymbol, Side::kBuy, 10000, 100, ++seq, kBaseTs));
  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.tracked_symbol_count(), 1u);
  EXPECT_EQ(detector.alert_count(), 0u);

  // Near-UINT64_MAX timestamps with a qualifying pump + reversal.
  const std::uint64_t near_max =
      std::numeric_limits<std::uint64_t>::max() - 10 * kSec;
  MomentumIgnitionDetector extreme(MomentumIgnitionConfig{}, &sink);
  SeqNum extreme_seq = 0;
  FeedUpwardPump(extreme, kPump, extreme_seq, near_max);
  extreme.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 500,
                            ++extreme_seq, near_max + 3 * kSec));
  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kMomentumIgnition);
}

TEST(MomentumDetectorTest, InvalidConfigValuesAreSanitized) {
  RecordingSink sink;
  MomentumIgnitionConfig config;
  config.min_price_move_bps = std::numeric_limits<double>::quiet_NaN();
  config.min_reversal_ratio = -2.0;
  config.min_ignition_qty = -10;
  MomentumIgnitionDetector detector(config, &sink);

  SeqNum seq = 0;
  FeedUpwardPump(detector, kPump, seq, kBaseTs);
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 500,
                             ++seq, kBaseTs + 3 * kSec));

  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);
  EXPECT_TRUE(std::isfinite(sink.alerts[0].score));
  EXPECT_TRUE(std::isfinite(detector.config().min_price_move_bps));
  EXPECT_TRUE(std::isfinite(detector.config().min_reversal_ratio));
}

TEST(MomentumDetectorTest, GlobalLruCapsRespected) {
  RecordingSink sink;
  MomentumIgnitionConfig config;
  config.max_accounts = 3;
  config.max_symbols = 2;
  config.max_trades_per_symbol_window = 4;
  MomentumIgnitionDetector detector(config, &sink);
  SeqNum seq = 0;

  for (AccountId account = 1; account <= 20; ++account) {
    for (SymbolId symbol = 1; symbol <= 5; ++symbol) {
      ++seq;
      detector.OnEvent(MakeTrade(account, account + 1000, symbol, Side::kBuy,
                                 10000 + static_cast<Price>(symbol) * 10, 100,
                                 seq, kBaseTs + seq * 100'000ULL));
    }
  }

  EXPECT_LE(detector.tracked_account_count(), 3u);
  EXPECT_LE(detector.tracked_symbol_count(), 2u);
}

TEST(MomentumDetectorTest, EvictedAccountStateIsResetByLru) {
  RecordingSink sink;
  MomentumIgnitionConfig config;
  config.max_accounts = 1;
  MomentumIgnitionDetector detector(config, &sink);
  SeqNum seq = 0;

  FeedUpwardPump(detector, kPump, seq, kBaseTs);
  ASSERT_EQ(detector.tracked_account_count(), 1u);

  // Trading by another account evicts kPump's qualified phase.
  detector.OnEvent(MakeTrade(777, kMaker, kSymbol, Side::kBuy, 10000, 100,
                             ++seq, kBaseTs + 2 * kSec + 100));
  EXPECT_EQ(detector.tracked_account_count(), 1u);

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 1000,
                             ++seq, kBaseTs + 3 * kSec));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(MomentumDetectorTest, MakerSideReversalAlsoCounts) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  FeedUpwardPump(detector, kPump, seq, kBaseTs);

  // kPump unwinds passively as maker while another account buys aggressively.
  detector.OnEvent(MakeTrade(5555, kPump, kSymbol, Side::kBuy, 10300, 500,
                             ++seq, kBaseTs + 3 * kSec));

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].account_id, kPump);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kMomentumIgnition);
}

TEST(MomentumDetectorTest, LargeQtyOverflowSaturatesSafely) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  constexpr Qty kHuge = std::numeric_limits<Qty>::max();

  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10000, kHuge,
                             ++seq, kBaseTs));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10300, kHuge,
                             ++seq, kBaseTs + kSec));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, kHuge,
                             ++seq, kBaseTs + 2 * kSec));

  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(MomentumDetectorTest, SelfTradeProducesNoAlertAndNoAccountState) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;

  // Account trades with itself through a 3% move and large quantity.
  detector.OnEvent(MakeTrade(kPump, kPump, kSymbol, Side::kBuy, 10000, 600,
                             ++seq, kBaseTs));
  detector.OnEvent(MakeTrade(kPump, kPump, kSymbol, Side::kBuy, 10300, 600,
                             ++seq, kBaseTs + kSec));
  detector.OnEvent(MakeTrade(kPump, kPump, kSymbol, Side::kSell, 10300, 600,
                             ++seq, kBaseTs + 2 * kSec));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  // Self-trades never reach ProcessParty, so no per-account position exists.
  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.tracked_symbol_count(), 1u);
}

TEST(MomentumDetectorTest, MakerSameDirectionFillDoesNotQualifyPhase) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;

  // kPump starts an unqualified buy phase: 300 qty, 0 bps move.
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10000, 300,
                             ++seq, kBaseTs));

  // kPump passively buys 400 @ 10300 as maker (aggressor sells to kPump).
  detector.OnEvent(MakeTrade(7777, kPump, kSymbol, Side::kSell, 10300, 400,
                             ++seq, kBaseTs + kSec));
  ASSERT_TRUE(sink.alerts.empty());

  // Aggressive sell by kPump must not alert; phase never qualified.
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 500,
                             ++seq, kBaseTs + 2 * kSec));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(MomentumDetectorTest, MakerSameDirectionFillDoesNotExtendPhase) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  FeedUpwardPump(detector, kPump, seq, kBaseTs);
  ASSERT_TRUE(sink.alerts.empty());

  // kPump passively buys 5000 more @ 10300 as maker (aggressor sells).
  // This must not raise peak_signed_qty beyond 1000.
  detector.OnEvent(MakeTrade(7777, kPump, kSymbol, Side::kSell, 10300, 5000,
                             ++seq, kBaseTs + 2 * kSec + 100'000ULL));

  // A 500-qty unwind is still enough to alert (50% of 1000).
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10300, 500,
                             ++seq, kBaseTs + 3 * kSec));
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].account_id, kPump);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kMomentumIgnition);
}

TEST(MomentumDetectorTest, OutOfOrderTradeUsesChronologicalPredecessorBaseline) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;
  constexpr AccountId kOther = 7777;

  // Symbol history: 10000 @ t0, then a future sample 10500 @ t+5s.
  detector.OnEvent(MakeTrade(kOther, kMaker, kSymbol, Side::kBuy, 10000, 100,
                             ++seq, kBaseTs));
  detector.OnEvent(MakeTrade(kOther, kMaker, kSymbol, Side::kBuy, 10500, 100,
                             ++seq, kBaseTs + 5 * kSec));

  // Out-of-order trade @ t+2s: chronological predecessor is 10000, so a
  // 10100 buy is +100 bps and immediately qualifies; using the future 10500
  // sample as baseline would yield 0 bps and never qualify.
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10100, 600,
                             ++seq, kBaseTs + 2 * kSec));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10100, 600,
                             ++seq, kBaseTs + 6 * kSec));

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].account_id, kPump);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kMomentumIgnition);
}

TEST(MomentumDetectorTest, ModerateImpactAlertsWithHighSeverity) {
  RecordingSink sink;
  MomentumIgnitionDetector detector(MomentumIgnitionConfig{}, &sink);
  SeqNum seq = 0;

  // +150 bps move: 100 <= impact_bps < 200, so severity must be kHigh.
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10000, 600,
                             ++seq, kBaseTs));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kBuy, 10150, 100,
                             ++seq, kBaseTs + kSec));
  detector.OnEvent(MakeTrade(kPump, kMaker, kSymbol, Side::kSell, 10150, 400,
                             ++seq, kBaseTs + 2 * kSec));

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kMomentumIgnition);
  EXPECT_EQ(sink.alerts[0].severity, Severity::kHigh);
  EXPECT_GE(sink.alerts[0].score, 100.0);
  EXPECT_LT(sink.alerts[0].score, 200.0);
}

}  // namespace
