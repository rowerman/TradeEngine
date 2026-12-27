#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "surveillance/detectors/cancel_ratio_detector.h"
#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertEvent;
using surveillance::CancelRatioConfig;
using surveillance::CancelRatioDetector;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;
using trading::AccountId;
using trading::OrderId;
using trading::SeqNum;
using trading::SymbolId;

constexpr AccountId kAccount = 101;
constexpr SymbolId kSymbol = 7;
constexpr std::uint64_t kBaseTs = 1'000'000'000ULL;
constexpr std::uint64_t kMs = 1'000'000ULL;

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
  std::vector<AlertEvent> alerts;
};

SurveillanceEvent MakeOrderNew(AccountId account, SymbolId symbol,
                               OrderId order_id, SeqNum seq,
                               std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderNew;
  event.account_id = account;
  event.symbol_id = symbol;
  event.order_id = order_id;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeOrderCancel(AccountId account, SymbolId symbol,
                                  OrderId order_id, SeqNum seq,
                                  std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderCancel;
  event.account_id = account;
  event.symbol_id = symbol;
  event.order_id = order_id;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

SurveillanceEvent MakeOrderReject(AccountId account, SymbolId symbol,
                                  OrderId order_id, SeqNum seq,
                                  std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderReject;
  event.account_id = account;
  event.symbol_id = symbol;
  event.order_id = order_id;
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

TEST(CancelRatioDetectorTest, SingleOrderAndCancelProducesNoAlert) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;

  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 1, ++seq, kBaseTs));
  // 1 order + 1 cancel = 100% cancel ratio and flash lifetime, but min_samples
  // protection must suppress the alert.
  detector.OnEvent(
      MakeOrderCancel(kAccount, kSymbol, 1, ++seq, kBaseTs + kMs));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 1u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(CancelRatioDetectorTest, MinSamplesMinusOneOrdersNoAlert) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;
  constexpr std::size_t kOrders = 19;  // min_samples(20) - 1

  for (std::size_t i = 0; i < kOrders; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol,
                                  static_cast<OrderId>(i + 1), ++seq,
                                  kBaseTs + i * 1000));
  }
  for (std::size_t i = 0; i < kOrders; ++i) {
    detector.OnEvent(MakeOrderCancel(
        kAccount, kSymbol, static_cast<OrderId>(i + 1), ++seq,
        kBaseTs + kMs + i * 1000));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(CancelRatioDetectorTest, FlashCancelPulseTriggersCriticalAlert) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;
  constexpr std::size_t kOrders = 25;

  for (std::size_t i = 0; i < kOrders; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol,
                                  static_cast<OrderId>(i + 1), ++seq,
                                  kBaseTs + i * 1000));
  }
  const std::uint64_t cancel_ts = kBaseTs + 2 * kMs;
  for (std::size_t i = 0; i < kOrders; ++i) {
    detector.OnEvent(MakeOrderCancel(
        kAccount, kSymbol, static_cast<OrderId>(i + 1), ++seq, cancel_ts));
  }

  ASSERT_FALSE(sink.alerts.empty());
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.rule, RuleKind::kAbnormalCancelRatio);
  EXPECT_EQ(alert.severity, Severity::kCritical);
  EXPECT_EQ(alert.account_id, kAccount);
  EXPECT_EQ(alert.counterparty_id, 0u);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 1u);
  EXPECT_EQ(alert.evidence_seq_end, 26u);
  EXPECT_GT(std::string(alert.summary).size(), 0u);
  EXPECT_NE(std::string(alert.summary).find("flash="), std::string::npos);
  EXPECT_EQ(detector.alert_count(), sink.alerts.size());
}

TEST(CancelRatioDetectorTest, SlowCancelsHighRatioTriggersHighNotCritical) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;
  constexpr std::size_t kOrders = 20;
  constexpr std::uint64_t kLifetimeNs = 15 * kMs;  // >= 10ms threshold

  for (std::size_t i = 0; i < kOrders; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol,
                                  static_cast<OrderId>(i + 1), ++seq,
                                  kBaseTs + i * 1000));
  }
  for (std::size_t i = 0; i < kOrders; ++i) {
    detector.OnEvent(MakeOrderCancel(
        kAccount, kSymbol, static_cast<OrderId>(i + 1), ++seq,
        kBaseTs + kLifetimeNs + i * 1000));
  }

  ASSERT_FALSE(sink.alerts.empty());
  for (const AlertEvent& alert : sink.alerts) {
    EXPECT_EQ(alert.rule, RuleKind::kAbnormalCancelRatio);
    EXPECT_EQ(alert.severity, Severity::kHigh);
    EXPECT_EQ(alert.account_id, kAccount);
    EXPECT_EQ(alert.counterparty_id, 0u);
    EXPECT_EQ(alert.symbol_id, kSymbol);
    EXPECT_NE(std::string(alert.summary).find("flash=0"),
              std::string::npos);
  }
  EXPECT_EQ(detector.alert_count(), sink.alerts.size());
}

TEST(CancelRatioDetectorTest, FlashLifetimeNanosecondBoundary) {
  RecordingSink sink;
  CancelRatioConfig config;
  config.min_samples = 1;
  CancelRatioDetector detector(config, &sink);
  SeqNum seq = 0;

  // Lifetime 9,999,999 ns is strictly below 10,000,000 ns -> flash cancel.
  detector.OnEvent(MakeOrderNew(1, kSymbol, 1, ++seq, kBaseTs));
  detector.OnEvent(
      MakeOrderCancel(1, kSymbol, 1, ++seq, kBaseTs + 9'999'999ULL));
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].account_id, 1u);
  EXPECT_EQ(sink.alerts[0].severity, Severity::kCritical);
  EXPECT_NE(std::string(sink.alerts[0].summary).find("flash=1"),
            std::string::npos);
  EXPECT_NE(std::string(sink.alerts[0].summary).find("last_life_ns=9999999"),
            std::string::npos);

  // Lifetime exactly 10,000,000 ns is not a flash cancel.
  detector.OnEvent(MakeOrderNew(2, kSymbol, 2, ++seq, kBaseTs));
  detector.OnEvent(
      MakeOrderCancel(2, kSymbol, 2, ++seq, kBaseTs + 10'000'000ULL));
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].account_id, 2u);
  EXPECT_EQ(sink.alerts[1].severity, Severity::kHigh);
  EXPECT_NE(std::string(sink.alerts[1].summary).find("flash=0"),
            std::string::npos);
  EXPECT_NE(std::string(sink.alerts[1].summary).find("last_life_ns=10000000"),
            std::string::npos);
}

TEST(CancelRatioDetectorTest, OrderBurstTriggersAlert) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;
  constexpr std::size_t kBurstOrders = 50;

  for (std::size_t i = 0; i < kBurstOrders; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol,
                                  static_cast<OrderId>(i + 1), ++seq,
                                  kBaseTs + i * kMs));
  }

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.rule, RuleKind::kAbnormalCancelRatio);
  EXPECT_EQ(alert.severity, Severity::kHigh);
  EXPECT_EQ(alert.account_id, kAccount);
  EXPECT_EQ(alert.counterparty_id, 0u);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 1u);
  EXPECT_EQ(alert.evidence_seq_end, 50u);
  EXPECT_TRUE(std::isfinite(alert.score));
  EXPECT_GT(alert.score, 0.0);
  EXPECT_NE(std::string(alert.summary).find("burst"), std::string::npos);
  EXPECT_EQ(detector.tracked_order_count(), 50u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(CancelRatioDetectorTest, LowCancelRatioNormalTradingProducesNoAlert) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;
  constexpr std::size_t kOrders = 25;
  constexpr std::size_t kCancels = 5;
  constexpr std::uint64_t kLifetimeNs = 15 * kMs;

  for (std::size_t i = 0; i < kOrders; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol,
                                  static_cast<OrderId>(i + 1), ++seq,
                                  kBaseTs + i * 1000));
  }
  for (std::size_t i = 0; i < kCancels; ++i) {
    detector.OnEvent(MakeOrderCancel(
        kAccount, kSymbol, static_cast<OrderId>(i + 1), ++seq,
        kBaseTs + kLifetimeNs + i * 1000));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(CancelRatioDetectorTest, GapClearsTaintedStatePreservesAlertIdentity) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;

  auto feed_burst = [&](AccountId account, SymbolId symbol,
                        OrderId order_base, std::uint64_t start_ts) {
    for (std::size_t i = 0; i < 50; ++i) {
      detector.OnEvent(MakeOrderNew(
          account, symbol, order_base + static_cast<OrderId>(i), ++seq,
          start_ts + i * kMs));
    }
  };

  feed_burst(kAccount, kSymbol, 1, kBaseTs);
  ASSERT_EQ(sink.alerts.size(), 1u);
  ASSERT_EQ(sink.alerts[0].alert_id, 0u);
  ASSERT_EQ(detector.alert_count(), 1u);
  EXPECT_EQ(detector.tracked_order_count(), 50u);

  detector.OnEvent(MakeGap(seq, kBaseTs + 100 * kMs));

  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);

  feed_burst(kAccount + 1, kSymbol + 1, 1000, kBaseTs + 1000 * kMs);

  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].alert_id, 1u);
  EXPECT_EQ(detector.alert_count(), 2u);

  detector.Reset();
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(CancelRatioDetectorTest, InvalidAndExtremeInputsHandledSafely) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;

  // Zero account_id events are ignored completely.
  detector.OnEvent(MakeOrderNew(0, kSymbol, 1, ++seq, kBaseTs));
  detector.OnEvent(MakeOrderCancel(0, kSymbol, 1, ++seq, kBaseTs + kMs));
  detector.OnEvent(MakeOrderReject(0, kSymbol, 1, ++seq, kBaseTs + kMs));
  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 0u);

  // Owner mismatch on cancel/reject must not remove the tracked order.
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 100, ++seq, kBaseTs));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
  detector.OnEvent(
      MakeOrderCancel(kAccount + 1, kSymbol, 100, ++seq, kBaseTs + kMs));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
  detector.OnEvent(
      MakeOrderCancel(kAccount, kSymbol + 1, 100, ++seq, kBaseTs + kMs));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
  detector.OnEvent(
      MakeOrderReject(kAccount + 1, kSymbol, 100, ++seq, kBaseTs + kMs));
  EXPECT_EQ(detector.tracked_order_count(), 1u);
  detector.OnEvent(
      MakeOrderReject(kAccount, kSymbol, 100, ++seq, kBaseTs + kMs));
  EXPECT_EQ(detector.tracked_order_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 0u);

  // cancel_ts_ns < submit_ts_ns must never underflow into a flash cancel.
  CancelRatioConfig underflow_config;
  underflow_config.min_samples = 1;
  underflow_config.max_cancel_ratio = 2.0;  // isolate flash trigger only
  CancelRatioDetector underflow_detector(underflow_config, &sink);
  underflow_detector.OnEvent(
      MakeOrderNew(kAccount, kSymbol, 200, 1, kBaseTs + 1000));
  underflow_detector.OnEvent(
      MakeOrderCancel(kAccount, kSymbol, 200, 2, kBaseTs));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(underflow_detector.tracked_order_count(), 0u);

  // Near-UINT64_MAX timestamps: safe subtraction for flash and underflow.
  RecordingSink extreme_sink;
  CancelRatioConfig extreme_config;
  extreme_config.min_samples = 1;
  extreme_config.max_cancel_ratio = 2.0;
  CancelRatioDetector extreme(extreme_config, &extreme_sink);
  const std::uint64_t near_max =
      std::numeric_limits<std::uint64_t>::max() - 1000;
  extreme.OnEvent(MakeOrderNew(kAccount, kSymbol, 55, 1, near_max));
  extreme.OnEvent(MakeOrderCancel(
      kAccount, kSymbol, 55, 2, std::numeric_limits<std::uint64_t>::max()));
  ASSERT_EQ(extreme_sink.alerts.size(), 1u);
  EXPECT_EQ(extreme_sink.alerts[0].rule, RuleKind::kAbnormalCancelRatio);
  EXPECT_EQ(extreme_sink.alerts[0].severity, Severity::kCritical);

  extreme.OnEvent(MakeOrderNew(
      kAccount + 2, kSymbol + 1, 56, 3, std::numeric_limits<std::uint64_t>::max()));
  extreme.OnEvent(MakeOrderCancel(
      kAccount + 2, kSymbol + 1, 56, 4,
      std::numeric_limits<std::uint64_t>::max() - 1));
  EXPECT_EQ(extreme_sink.alerts.size(), 1u);
  EXPECT_EQ(extreme.tracked_order_count(), 0u);
}

TEST(CancelRatioDetectorTest, GlobalLruCapsRespected) {
  RecordingSink sink;
  CancelRatioConfig config;
  config.max_accounts = 3;
  config.max_orders = 5;
  config.min_samples = 1'000'000;
  config.min_order_burst_rate = 1'000'000;
  CancelRatioDetector detector(config, &sink);
  SeqNum seq = 0;
  OrderId order_id = 0;

  for (AccountId account = 1; account <= 20; ++account) {
    for (SymbolId symbol = 1; symbol <= 5; ++symbol) {
      ++seq;
      detector.OnEvent(MakeOrderNew(account, symbol, ++order_id, seq,
                                    kBaseTs + seq * kMs));
    }
  }

  EXPECT_EQ(detector.tracked_account_count(), 3u);
  EXPECT_EQ(detector.tracked_order_count(), 5u);
  EXPECT_TRUE(sink.alerts.empty());
}

TEST(CancelRatioDetectorTest, InvalidConfigValuesAreSanitized) {
  RecordingSink sink;
  CancelRatioConfig config;
  config.max_cancel_ratio = std::numeric_limits<double>::quiet_NaN();
  config.min_flash_cancel_ratio = -1.0;
  config.min_samples = 1;
  CancelRatioDetector detector(config, &sink);

  EXPECT_TRUE(std::isfinite(detector.config().max_cancel_ratio));
  EXPECT_GE(detector.config().max_cancel_ratio, 0.0);
  EXPECT_TRUE(std::isfinite(detector.config().min_flash_cancel_ratio));
  EXPECT_GE(detector.config().min_flash_cancel_ratio, 0.0);

  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 1, 1, kBaseTs));
  detector.OnEvent(MakeOrderCancel(kAccount, kSymbol, 1, 2, kBaseTs + kMs));

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kAbnormalCancelRatio);
  EXPECT_EQ(sink.alerts[0].severity, Severity::kCritical);
  EXPECT_TRUE(std::isfinite(sink.alerts[0].score));
}

TEST(CancelRatioDetectorTest, LateCancelAfterAdvanceDoesNotEmitSpuriousAlert) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;

  // Phase 1: 19 orders (< min_samples 20) with 18 stale flash cancels.
  for (std::size_t i = 0; i < 19; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol,
                                  static_cast<OrderId>(i + 1), ++seq,
                                  kBaseTs));
  }
  for (std::size_t i = 0; i < 18; ++i) {
    detector.OnEvent(MakeOrderCancel(kAccount, kSymbol,
                                     static_cast<OrderId>(i + 1), ++seq,
                                     kBaseTs + kMs));
  }
  EXPECT_TRUE(sink.alerts.empty());

  // Phase 2: advance well past window_ns with 20 fresh orders.
  const std::uint64_t t2 = kBaseTs + 15'000'000'000ULL;
  for (std::size_t i = 0; i < 20; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol,
                                  static_cast<OrderId>(100 + i), ++seq, t2));
  }
  EXPECT_TRUE(sink.alerts.empty());

  // Phase 3: late cancel at t=1ms referencing the remaining old order.
  // Must not re-enter the expired cancel window or emit an alert.
  detector.OnEvent(
      MakeOrderCancel(kAccount, kSymbol, 19, ++seq, kBaseTs + kMs));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 20u);
}

TEST(CancelRatioDetectorTest, LateOrderNewOutsideBurstWindowNoExtraAlert) {
  RecordingSink sink;
  CancelRatioDetector detector(CancelRatioConfig{}, &sink);
  SeqNum seq = 0;
  const std::uint64_t start = kBaseTs + 20'000'000'000ULL;

  for (std::size_t i = 0; i < 50; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, static_cast<OrderId>(i + 1), ++seq,
        start + i * kMs));
  }
  ASSERT_EQ(sink.alerts.size(), 1u);

  // Late order 2s before the watermark: inside order window_ns (10s) but
  // outside burst_window_ns (1s). Must not re-emit a burst alert.
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 1000, ++seq,
                                start - 2'000'000'000ULL));

  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(CancelRatioDetectorTest, OwnerMismatchedCancelDoesNotPolluteAccounts) {
  RecordingSink sink;
  CancelRatioConfig config;
  config.min_samples = 1;
  config.max_cancel_ratio = 0.5;
  CancelRatioDetector detector(config, &sink);
  SeqNum seq = 0;

  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 1, ++seq, kBaseTs));
  detector.OnEvent(MakeOrderNew(kAccount + 1, kSymbol, 2, ++seq, kBaseTs));
  ASSERT_EQ(detector.tracked_account_count(), 2u);
  ASSERT_EQ(detector.tracked_order_count(), 2u);

  // Wrong account: must not create/update (kAccount+1, kSymbol) state or emit.
  detector.OnEvent(MakeOrderCancel(kAccount + 1, kSymbol, 1, ++seq,
                                   kBaseTs + 15 * kMs));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 2u);
  EXPECT_EQ(detector.tracked_order_count(), 2u);

  // Wrong symbol: must not create (kAccount, kSymbol+1) account state.
  detector.OnEvent(MakeOrderCancel(kAccount, kSymbol + 1, 2, ++seq,
                                   kBaseTs + 15 * kMs));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 2u);
  EXPECT_EQ(detector.tracked_order_count(), 2u);
}

TEST(CancelRatioDetectorTest, RollingWindowAgesOutOrdersAndCancels) {
  RecordingSink sink;
  CancelRatioConfig config;
  config.window_ns = 1'000'000'000ULL;  // 1s
  config.min_samples = 2;
  config.max_cancel_ratio = 0.6;
  CancelRatioDetector detector(config, &sink);
  SeqNum seq = 0;

  // Phase 1: two orders with slow cancels trigger a ratio alert.
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 1, ++seq, kBaseTs));
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 2, ++seq, kBaseTs));
  detector.OnEvent(
      MakeOrderCancel(kAccount, kSymbol, 1, ++seq, kBaseTs + 15 * kMs));
  EXPECT_TRUE(sink.alerts.empty());
  detector.OnEvent(
      MakeOrderCancel(kAccount, kSymbol, 2, ++seq, kBaseTs + 15 * kMs));
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_NE(std::string(sink.alerts[0].summary).find("cancels=2 orders=2"),
            std::string::npos);
  EXPECT_NE(std::string(sink.alerts[0].summary).find("flash=0"),
            std::string::npos);

  // Phase 2: two windows later all prior state has aged out; only the fresh
  // window's two orders and cancels are counted.
  const std::uint64_t t1 = kBaseTs + 2'000'000'000ULL;
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 3, ++seq, t1));
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, 4, ++seq, t1));
  detector.OnEvent(
      MakeOrderCancel(kAccount, kSymbol, 3, ++seq, t1 + 15 * kMs));
  detector.OnEvent(
      MakeOrderCancel(kAccount, kSymbol, 4, ++seq, t1 + 15 * kMs));

  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_NE(std::string(sink.alerts[1].summary).find("cancels=2 orders=2"),
            std::string::npos);
  EXPECT_NE(std::string(sink.alerts[1].summary).find("flash=0"),
            std::string::npos);
  EXPECT_EQ(detector.tracked_account_count(), 1u);
}

}  // namespace
