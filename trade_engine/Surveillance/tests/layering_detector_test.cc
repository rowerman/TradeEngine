#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "surveillance/detectors/layering_detector.h"
#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertEvent;
using surveillance::ISurveillanceSink;
using surveillance::LayeringConfig;
using surveillance::LayeringDetector;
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
using trading::Side;
using trading::SymbolId;

constexpr AccountId kAccount = 42;
constexpr SymbolId kSymbol = 7;
constexpr std::uint64_t kBaseTs = 1'000'000'000ULL;
constexpr std::uint64_t kMs = 1'000'000ULL;

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
  std::vector<AlertEvent> alerts;
};

SurveillanceEvent MakeOrderNew(AccountId account, SymbolId symbol, Side side,
                               OrderId order_id, Price price, Qty qty,
                               SeqNum seq, std::uint64_t ts,
                               OrderType order_type = OrderType::kLimit) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderNew;
  event.order_type = order_type;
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

SurveillanceEvent MakeCancel(AccountId account, SymbolId symbol, Side side,
                             OrderId order_id, SeqNum seq,
                             std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kOrderCancel;
  event.account_id = account;
  event.symbol_id = symbol;
  event.side = side;
  event.order_id = order_id;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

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

SurveillanceEvent MakeGap(SeqNum seq, std::uint64_t ts) {
  SurveillanceEvent event{};
  event.event_kind = SurveillanceEventKind::kGap;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  return event;
}

void FeedStackBurst(LayeringDetector& detector, AccountId account,
                    SymbolId symbol, Side side, OrderId first_order_id,
                    SeqNum first_new_seq, SeqNum first_cancel_seq,
                    std::uint64_t ts_base, Qty qty = 500) {
  const Price base_price = 10000;
  const Price step = side == Side::kBuy ? -20 : 20;
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        account, symbol, side, first_order_id + i,
        base_price + step * static_cast<Price>(i), qty, first_new_seq + i,
        ts_base + i * 100 * kMs));
  }
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(account, symbol, side, first_order_id + i,
                                first_cancel_seq + i,
                                ts_base + (1000 + i * 100) * kMs));
  }
}

TEST(LayeringDetectorTest, SynchronizedBuyStackBatchCancelTriggersAlert) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 1001 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + i * 100 * kMs));
  }
  EXPECT_EQ(detector.tracked_order_count(), 4u);

  detector.OnEvent(
      MakeCancel(kAccount, kSymbol, Side::kBuy, 1001, 20, kBaseTs + 1000 * kMs));
  detector.OnEvent(
      MakeCancel(kAccount, kSymbol, Side::kBuy, 1002, 21, kBaseTs + 1100 * kMs));
  detector.OnEvent(
      MakeCancel(kAccount, kSymbol, Side::kBuy, 1003, 22, kBaseTs + 1200 * kMs));
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);

  detector.OnEvent(
      MakeCancel(kAccount, kSymbol, Side::kBuy, 1004, 23, kBaseTs + 1300 * kMs));

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.alert_id, 0u);
  EXPECT_EQ(alert.rule, RuleKind::kLayering);
  EXPECT_EQ(alert.severity, Severity::kHigh);
  EXPECT_EQ(alert.account_id, kAccount);
  EXPECT_EQ(alert.counterparty_id, 0u);
  EXPECT_EQ(alert.symbol_id, kSymbol);
  EXPECT_EQ(alert.evidence_seq_start, 10u);
  EXPECT_EQ(alert.evidence_seq_end, 23u);
  EXPECT_EQ(alert.ts_ns, kBaseTs + 1300 * kMs);
  EXPECT_GT(alert.score, 0.0);
  EXPECT_GT(std::string(alert.summary).size(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(LayeringDetectorTest, SynchronizedSellStackBatchCancelTriggersAlert) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  FeedStackBurst(detector, /*account=*/77, /*symbol=*/8, Side::kSell,
                 /*first_order_id=*/2001, /*first_new_seq=*/30,
                 /*first_cancel_seq=*/40, kBaseTs);

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts[0];
  EXPECT_EQ(alert.rule, RuleKind::kLayering);
  EXPECT_EQ(alert.account_id, 77u);
  EXPECT_EQ(alert.symbol_id, 8u);
  EXPECT_EQ(alert.evidence_seq_start, 30u);
  EXPECT_EQ(alert.evidence_seq_end, 43u);
  EXPECT_GT(std::string(alert.summary).size(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(LayeringDetectorTest, SinglePriceLevelProducesNoAlert) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol, Side::kBuy, 3001 + i,
                                  10000, 500, 10 + i,
                                  kBaseTs + i * 100 * kMs));
  }
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 3001 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(LayeringDetectorTest, TwoPriceLevelsProduceNoAlert) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  const Price prices[4] = {10000, 10000, 9980, 9980};
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol, Side::kBuy, 4001 + i,
                                  prices[i], 500, 10 + i,
                                  kBaseTs + i * 100 * kMs));
  }
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 4001 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(LayeringDetectorTest, SlowCancelsBeyondBurstWindowProduceNoAlert) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 5001 + i,
        10000 - static_cast<Price>(i) * 20, 1000, 10 + i,
        kBaseTs + i * 100 * kMs));
  }
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 5001 + i,
                                20 + i, kBaseTs + (1000 + i * 3000) * kMs));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(LayeringDetectorTest, SmallOrdersBelowMinLayerQtyProduceNoAlert) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 6001 + i,
        10000 - static_cast<Price>(i) * 20, 400, 10 + i,
        kBaseTs + i * 100 * kMs));
  }
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 6001 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(LayeringDetectorTest, RequireFillOrMove_NoSignalProducesNoAlert) {
  LayeringConfig config;
  config.require_opposite_fill_or_move = true;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  FeedStackBurst(detector, kAccount, kSymbol, Side::kBuy, 7001, 10, 20,
                 kBaseTs);

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(LayeringDetectorTest, RequireFillOrMove_OppositeFillTriggersAlert) {
  LayeringConfig config;
  config.require_opposite_fill_or_move = true;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 8001 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + i * 100 * kMs));
  }
  // Opposite-side (sell) fill by the same account before the batch cancel.
  detector.OnEvent(MakeTrade(kAccount, 0, kSymbol, Side::kSell, 10000, 100,
                             /*seq=*/14, kBaseTs + 700 * kMs));
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 8001 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kLayering);
  EXPECT_EQ(sink.alerts[0].account_id, kAccount);
}

TEST(LayeringDetectorTest, RequireFillOrMove_FavorableTopMoveTriggersAlert) {
  LayeringConfig config;
  config.require_opposite_fill_or_move = true;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  detector.OnEvent(MakeBookTop(kSymbol, Side::kBuy, 10000, 100, 1, kBaseTs));
  detector.OnEvent(
      MakeBookTop(kSymbol, Side::kSell, 10001, 100, 2, kBaseTs));

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 9001 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + (100 + i * 100) * kMs));
  }

  // Favorable top-of-book move: best bid rises above placement snapshot.
  detector.OnEvent(
      MakeBookTop(kSymbol, Side::kBuy, 10050, 100, 14, kBaseTs + 700 * kMs));

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 9001 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kLayering);
  EXPECT_EQ(sink.alerts[0].account_id, kAccount);
}

TEST(LayeringDetectorTest, GapClearsStateAndPreservesAlertIdMonotonicity) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  FeedStackBurst(detector, kAccount, kSymbol, Side::kBuy, 1001, 10, 20,
                 kBaseTs);
  ASSERT_EQ(sink.alerts.size(), 1u);
  ASSERT_EQ(detector.alert_count(), 1u);

  // Leave pending orders and top-of-book state that the gap must clear.
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, Side::kBuy, 5001, 10000,
                                500, 100, kBaseTs + 1500 * kMs));
  detector.OnEvent(
      MakeBookTop(kSymbol, Side::kBuy, 10000, 100, 101, kBaseTs + 1500 * kMs));
  ASSERT_EQ(detector.tracked_order_count(), 1u);
  ASSERT_EQ(detector.tracked_symbol_count(), 1u);

  detector.OnEvent(MakeGap(200, kBaseTs + 1600 * kMs));

  EXPECT_EQ(detector.tracked_order_count(), 0u);
  EXPECT_EQ(detector.tracked_account_count(), 0u);
  EXPECT_EQ(detector.tracked_symbol_count(), 0u);
  EXPECT_EQ(detector.alert_count(), 1u);
  EXPECT_EQ(sink.alerts.size(), 1u);

  // Canceling a pre-gap order after the gap must not emit an alert.
  detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 5001, 201,
                              kBaseTs + 1700 * kMs));
  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(detector.alert_count(), 1u);

  // A fresh burst after the gap continues alert_id monotonically.
  FeedStackBurst(detector, kAccount, kSymbol, Side::kBuy, 2001, 300, 310,
                 kBaseTs + 5000 * kMs);
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].alert_id, sink.alerts[0].alert_id + 1);
  EXPECT_EQ(detector.alert_count(), 2u);
}

TEST(LayeringDetectorTest, GlobalLruCapsRespectedUnderHighCardinality) {
  LayeringConfig config;
  config.max_tracked_orders = 8;
  config.max_tracked_accounts = 4;
  config.max_tracked_symbols = 4;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  for (std::uint64_t i = 0; i < 100; ++i) {
    const SymbolId symbol = static_cast<SymbolId>(1 + (i % 20));
    const std::uint64_t ts = kBaseTs + i * kMs;
    detector.OnEvent(MakeOrderNew(1000 + i, symbol, Side::kBuy, 5000 + i,
                                  10000 + static_cast<Price>(i), 500, i + 1,
                                  ts));
    detector.OnEvent(MakeBookTop(symbol, Side::kBuy,
                                 10000 + static_cast<Price>(i), 100,
                                 1000 + i, ts));
    detector.OnEvent(MakeTrade(2000 + i, 0, symbol, Side::kBuy, 10000, 10,
                               2000 + i, ts));
  }

  EXPECT_EQ(detector.tracked_order_count(), 8u);
  EXPECT_EQ(detector.tracked_account_count(), 4u);
  EXPECT_EQ(detector.tracked_symbol_count(), 4u);
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_TRUE(sink.alerts.empty());
}

TEST(LayeringDetectorTest, LateOutOfWindowCancelProducesNoFalsePositive) {
  LayeringConfig config;
  config.cancel_burst_window_ns = 1'000'000'000ULL;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 6001 + i,
        10000 - static_cast<Price>(i) * 20, 700, 10 + i,
        kBaseTs + i * 10 * kMs));
  }

  detector.OnEvent(
      MakeCancel(kAccount, kSymbol, Side::kBuy, 6001, 20, kBaseTs + 2000 * kMs));
  detector.OnEvent(
      MakeCancel(kAccount, kSymbol, Side::kBuy, 6002, 21, kBaseTs + 2100 * kMs));
  EXPECT_TRUE(sink.alerts.empty());

  // Watermark is base+2100ms; this cancel is 1600ms stale (> 1s burst window)
  // and must be ignored rather than completing a spurious 3-level burst.
  detector.OnEvent(
      MakeCancel(kAccount, kSymbol, Side::kBuy, 6003, 22, kBaseTs + 500 * kMs));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 1u);
}

TEST(LayeringDetectorTest, NonRestingOrderTypesProduceNoFalsePositive) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  const OrderType types[4] = {OrderType::kIOC, OrderType::kMarket,
                              OrderType::kIOC, OrderType::kFOK};
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(kAccount, kSymbol, Side::kBuy, 7001 + i,
                                  10000 - static_cast<Price>(i) * 20, 500,
                                  10 + i, kBaseTs + i * 100 * kMs, types[i]));
  }
  EXPECT_EQ(detector.tracked_order_count(), 0u);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 7001 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

TEST(LayeringDetectorTest, TrailingLegOfSameBurstDoesNotDuplicateAlert) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  for (std::uint64_t i = 0; i < 5; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 8001 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + i * 100 * kMs));
  }
  for (std::uint64_t i = 0; i < 5; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 8001 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_end, 23u);
  EXPECT_EQ(detector.alert_count(), 1u);
}

TEST(LayeringDetectorTest, RequireFillOrMove_MakerRoleOppositeFillTriggersAlert) {
  LayeringConfig config;
  config.require_opposite_fill_or_move = true;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 8501 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + i * 100 * kMs));
  }
  // Counterparty (maker) is the layering account: aggressor buys, so the
  // layering account receives an opposite-side (sell) fill.
  detector.OnEvent(MakeTrade(/*aggressor=*/99, /*counterparty=*/kAccount,
                             kSymbol, Side::kBuy, 10000, 100, /*seq=*/14,
                             kBaseTs + 700 * kMs));
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 8501 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kLayering);
  EXPECT_EQ(sink.alerts[0].account_id, kAccount);
}

TEST(LayeringDetectorTest, RequireFillOrMove_OutOfOrderFutureFillDoesNotMaskPrecedingFill) {
  LayeringConfig config;
  config.require_opposite_fill_or_move = true;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 8601 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + i * 100 * kMs));
  }
  // Valid preceding opposite-side fill.
  detector.OnEvent(MakeTrade(kAccount, 0, kSymbol, Side::kSell, 10000, 100,
                             /*seq=*/14, kBaseTs + 700 * kMs));
  // Out-of-order future fill that is after every cancel timestamp.
  detector.OnEvent(MakeTrade(kAccount, 0, kSymbol, Side::kSell, 10000, 100,
                             /*seq=*/15, kBaseTs + 2000 * kMs));
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 8601 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kLayering);
  EXPECT_EQ(sink.alerts[0].account_id, kAccount);
}

TEST(LayeringDetectorTest, MinTotalLayerQtyRejection) {
  RecordingSink sink;
  LayeringDetector detector(LayeringConfig{}, &sink);

  // 3 distinct levels * 500 = 1500 < default 2000 min total.
  for (std::uint64_t i = 0; i < 3; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 8701 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + i * 100 * kMs));
  }
  for (std::uint64_t i = 0; i < 3; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 8701 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(LayeringDetectorTest, StackWindowExpiryPreventsAlertOnRapidCancel) {
  LayeringConfig config;
  config.stack_window_ns = 5'000'000'000ULL;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  // Slow stacking spanning 18s, then rapid batch cancel.
  const std::uint64_t kSeconds = 1000 * kMs;
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 8801 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + i * 6 * kSeconds));
  }
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 8801 + i,
                                20 + i,
                                kBaseTs + 19 * kSeconds + i * 100 * kMs));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(LayeringDetectorTest, InvalidBookTopClearsQuoteWithoutFavorableMove) {
  LayeringConfig config;
  config.require_opposite_fill_or_move = true;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  detector.OnEvent(
      MakeBookTop(kSymbol, Side::kSell, 10000, 100, 1, kBaseTs));

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kSell, 8901 + i,
        10000 + static_cast<Price>(i) * 20, 500, 10 + i,
        kBaseTs + i * 100 * kMs));
  }

  // Invalid book top must clear the ask quote rather than store a bogus
  // (favorable) price.
  detector.OnEvent(
      MakeBookTop(kSymbol, Side::kSell, 0, 100, 14, kBaseTs + 500 * kMs));
  detector.OnEvent(
      MakeBookTop(kSymbol, Side::kSell, 10000, 0, 15, kBaseTs + 600 * kMs));
  // Invalid book top for an untracked symbol must not create state.
  const SymbolId kOtherSymbol = 99;
  detector.OnEvent(MakeBookTop(kOtherSymbol, Side::kSell, -5, 100, 16,
                               kBaseTs + 650 * kMs));
  EXPECT_EQ(detector.tracked_symbol_count(), 1u);

  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kSell, 8901 + i,
                                20 + i, kBaseTs + (1000 + i * 100) * kMs));
  }

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
}

TEST(LayeringDetectorTest, NearUint64MaxTimestampsNoUnderflow) {
  LayeringConfig config;
  config.require_opposite_fill_or_move = true;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  const std::uint64_t kNearMaxBase =
      std::numeric_limits<std::uint64_t>::max() - 600'000'000ULL;
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeOrderNew(
        kAccount, kSymbol, Side::kBuy, 9001 + i,
        10000 - static_cast<Price>(i) * 20, 500, 10 + i,
        kNearMaxBase + i * 10 * kMs));
  }
  detector.OnEvent(MakeTrade(kAccount, 0, kSymbol, Side::kSell, 10000, 100,
                             /*seq=*/14, kNearMaxBase + 100 * kMs));
  for (std::uint64_t i = 0; i < 4; ++i) {
    detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 9001 + i,
                                20 + i,
                                kNearMaxBase + 200 * kMs + i * 10 * kMs));
  }

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kLayering);
  EXPECT_EQ(sink.alerts[0].ts_ns, kNearMaxBase + 230 * kMs);
}

TEST(LayeringDetectorTest, SideIsolationNoCombinedAlert) {
  LayeringConfig config;
  config.min_total_layer_qty = 1500;
  RecordingSink sink;
  LayeringDetector detector(config, &sink);

  // 2 buy levels + 2 sell levels on the same account/symbol. Merging sides
  // would yield 4 levels / 2000 qty and alert; per-side state must not.
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, Side::kBuy, 9101, 10000,
                                500, 10, kBaseTs + 0 * kMs));
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, Side::kBuy, 9102, 9980,
                                500, 11, kBaseTs + 100 * kMs));
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, Side::kSell, 9103, 10020,
                                500, 12, kBaseTs + 200 * kMs));
  detector.OnEvent(MakeOrderNew(kAccount, kSymbol, Side::kSell, 9104, 10040,
                                500, 13, kBaseTs + 300 * kMs));

  detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 9101, 20,
                              kBaseTs + 1000 * kMs));
  detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kBuy, 9102, 21,
                              kBaseTs + 1050 * kMs));
  detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kSell, 9103, 22,
                              kBaseTs + 1100 * kMs));
  detector.OnEvent(MakeCancel(kAccount, kSymbol, Side::kSell, 9104, 23,
                              kBaseTs + 1150 * kMs));

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(detector.alert_count(), 0u);
  EXPECT_EQ(detector.tracked_order_count(), 0u);
}

}  // namespace
