#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertEvent;
using surveillance::CanonicalAccountPair;
using surveillance::CopySummary;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;

TEST(SurveillanceTypesTest, RuleKindValues) {
  EXPECT_EQ(static_cast<std::uint8_t>(RuleKind::kSpoofing), 0);
  EXPECT_EQ(static_cast<std::uint8_t>(RuleKind::kWashTrade), 1);
  EXPECT_EQ(static_cast<std::uint8_t>(RuleKind::kLayering), 2);
  EXPECT_EQ(static_cast<std::uint8_t>(RuleKind::kMomentumIgnition), 3);
  EXPECT_EQ(static_cast<std::uint8_t>(RuleKind::kAbnormalCancelRatio), 4);
  EXPECT_EQ(static_cast<std::uint8_t>(RuleKind::kAuctionManipulation), 5);
  EXPECT_EQ(static_cast<std::uint8_t>(RuleKind::kSurveillanceGap), 6);
  EXPECT_EQ(sizeof(RuleKind), sizeof(std::uint8_t));
}

TEST(SurveillanceTypesTest, SeverityOrdering) {
  EXPECT_EQ(static_cast<std::uint8_t>(Severity::kInfo), 0);
  EXPECT_EQ(static_cast<std::uint8_t>(Severity::kLow), 1);
  EXPECT_EQ(static_cast<std::uint8_t>(Severity::kMedium), 2);
  EXPECT_EQ(static_cast<std::uint8_t>(Severity::kHigh), 3);
  EXPECT_EQ(static_cast<std::uint8_t>(Severity::kCritical), 4);
  EXPECT_LT(static_cast<std::uint8_t>(Severity::kInfo),
            static_cast<std::uint8_t>(Severity::kLow));
  EXPECT_LT(static_cast<std::uint8_t>(Severity::kLow),
            static_cast<std::uint8_t>(Severity::kMedium));
  EXPECT_LT(static_cast<std::uint8_t>(Severity::kMedium),
            static_cast<std::uint8_t>(Severity::kHigh));
  EXPECT_LT(static_cast<std::uint8_t>(Severity::kHigh),
            static_cast<std::uint8_t>(Severity::kCritical));
}

TEST(SurveillanceTypesTest, SurveillanceEventKindValues) {
  EXPECT_EQ(static_cast<std::uint8_t>(SurveillanceEventKind::kOrderNew), 0);
  EXPECT_EQ(static_cast<std::uint8_t>(SurveillanceEventKind::kOrderCancel), 1);
  EXPECT_EQ(static_cast<std::uint8_t>(SurveillanceEventKind::kOrderReject), 2);
  EXPECT_EQ(static_cast<std::uint8_t>(SurveillanceEventKind::kTrade), 3);
  EXPECT_EQ(static_cast<std::uint8_t>(SurveillanceEventKind::kBookTop), 4);
  EXPECT_EQ(static_cast<std::uint8_t>(SurveillanceEventKind::kReferencePrice), 5);
  EXPECT_EQ(static_cast<std::uint8_t>(SurveillanceEventKind::kSessionPhaseChange), 6);
  EXPECT_EQ(static_cast<std::uint8_t>(SurveillanceEventKind::kGap), 7);
  EXPECT_EQ(sizeof(SurveillanceEventKind), sizeof(std::uint8_t));
}

TEST(SurveillanceTypesTest, EventLayoutIsCompactAndTrivial) {
  static_assert(std::is_standard_layout_v<SurveillanceEvent>);
  static_assert(std::is_trivially_copyable_v<SurveillanceEvent>);
  static_assert(std::has_unique_object_representations_v<SurveillanceEvent>);
  static_assert(sizeof(SurveillanceEvent) <= 128);
  EXPECT_EQ(sizeof(SurveillanceEvent), 88u);
  EXPECT_EQ(alignof(SurveillanceEvent), 8u);
}

TEST(SurveillanceTypesTest, AlertLayoutIsCompactAndTrivial) {
  static_assert(std::is_standard_layout_v<AlertEvent>);
  static_assert(std::is_trivially_copyable_v<AlertEvent>);
  static_assert(sizeof(AlertEvent) <= 224);
  EXPECT_EQ(sizeof(AlertEvent), 208u);
  EXPECT_EQ(alignof(AlertEvent), 8u);
  EXPECT_EQ(sizeof(AlertEvent::summary), 128u);
}

TEST(SurveillanceTypesTest, AlertExplicitPaddingZeroInitialized) {
  static_assert(sizeof(AlertEvent::pad0) == 6);
  static_assert(sizeof(AlertEvent::pad1) == 4);
  AlertEvent alert;  // default-init exercises member initializers, not value-init
  for (const std::uint8_t b : alert.pad0) {
    EXPECT_EQ(b, 0u);
  }
  for (const std::uint8_t b : alert.pad1) {
    EXPECT_EQ(b, 0u);
  }
}

TEST(SurveillanceTypesTest, ZeroInitDefaults) {
  const SurveillanceEvent event{};
  EXPECT_EQ(event.event_ts_ns, 0u);
  EXPECT_EQ(event.seq_no, 0u);
  EXPECT_EQ(event.seq_end, 0u);
  EXPECT_EQ(event.event_kind, SurveillanceEventKind::kOrderNew);
  EXPECT_EQ(event.side, trading::Side::kBuy);
  EXPECT_EQ(event.order_type, trading::OrderType::kLimit);
  EXPECT_EQ(event.session_phase, trading::SessionPhase::kContinuous);
  EXPECT_EQ(event.symbol_id, 0u);
  EXPECT_EQ(event.account_id, 0u);
  EXPECT_EQ(event.counterparty_id, 0u);
  EXPECT_EQ(event.order_id, 0u);
  EXPECT_EQ(event.trade_id, 0u);
  EXPECT_EQ(event.price, 0);
  EXPECT_EQ(event.qty, 0);
  EXPECT_EQ(event.reference_price, 0);

  const AlertEvent alert{};
  EXPECT_EQ(alert.alert_id, 0u);
  EXPECT_EQ(alert.ts_ns, 0u);
  EXPECT_EQ(alert.rule, RuleKind::kSpoofing);
  EXPECT_EQ(alert.severity, Severity::kLow);
  EXPECT_EQ(alert.account_id, 0u);
  EXPECT_EQ(alert.counterparty_id, 0u);
  EXPECT_EQ(alert.symbol_id, 0u);
  EXPECT_EQ(alert.evidence_seq_start, 0u);
  EXPECT_EQ(alert.evidence_seq_end, 0u);
  EXPECT_EQ(alert.suppressed_count, 0u);
  EXPECT_EQ(alert.reserved, 0u);
  EXPECT_DOUBLE_EQ(alert.score, 0.0);
  for (const char c : alert.summary) {
    EXPECT_EQ(c, '\0');
  }
}

TEST(SurveillanceTypesTest, CopySummaryEmptyString) {
  AlertEvent alert{};
  std::memset(alert.summary, 'x', sizeof(alert.summary));
  CopySummary(alert, "");
  EXPECT_EQ(std::string_view(alert.summary).size(), 0u);
  EXPECT_EQ(alert.summary[0], '\0');
  for (const char c : alert.summary) {
    EXPECT_EQ(c, '\0');
  }
}

TEST(SurveillanceTypesTest, CopySummaryDefaultConstructedStringView) {
  AlertEvent alert{};
  const std::string_view empty{};
  ASSERT_EQ(empty.data(), nullptr);
  CopySummary(alert, empty);
  for (const char c : alert.summary) {
    EXPECT_EQ(c, '\0');
  }
}

TEST(SurveillanceTypesTest, CopySummaryExact127Chars) {
  AlertEvent alert{};
  const std::string text(127, 'a');
  CopySummary(alert, text);
  EXPECT_EQ(std::string_view(alert.summary).size(), 127u);
  EXPECT_EQ(alert.summary[127], '\0');
  EXPECT_EQ(std::string_view(alert.summary), text);
}

TEST(SurveillanceTypesTest, CopySummary128CharsTruncatesTo127) {
  AlertEvent alert{};
  const std::string text(128, 'b');
  CopySummary(alert, text);
  EXPECT_EQ(std::string_view(alert.summary).size(), 127u);
  EXPECT_EQ(alert.summary[127], '\0');
  EXPECT_EQ(std::string_view(alert.summary), std::string_view(text).substr(0, 127));
}

TEST(SurveillanceTypesTest, CopySummaryLongStringTruncatesAndClearsTail) {
  AlertEvent alert{};
  std::memset(alert.summary, 'z', sizeof(alert.summary));
  const std::string text(300, 'c');
  CopySummary(alert, text);
  EXPECT_EQ(std::string_view(alert.summary).size(), 127u);
  EXPECT_EQ(alert.summary[127], '\0');
  EXPECT_EQ(std::string_view(alert.summary), std::string_view(text).substr(0, 127));

  // Shorter follow-up write must not leave stale bytes after the NUL.
  CopySummary(alert, "short");
  EXPECT_EQ(std::string_view(alert.summary), "short");
  for (std::size_t i = 5; i < sizeof(alert.summary); ++i) {
    EXPECT_EQ(alert.summary[i], '\0');
  }
}

TEST(SurveillanceTypesTest, CanonicalAccountPairOrdersAccounts) {
  using Pair = std::pair<trading::AccountId, trading::AccountId>;
  static_assert(CanonicalAccountPair(42, 7).first == 7u);
  static_assert(CanonicalAccountPair(42, 7).second == 42u);
  static_assert(CanonicalAccountPair(7, 42).first == 7u);
  static_assert(CanonicalAccountPair(7, 42).second == 42u);
  EXPECT_EQ(CanonicalAccountPair(42, 7), (Pair{7u, 42u}));
  EXPECT_EQ(CanonicalAccountPair(7, 42), (Pair{7u, 42u}));
  EXPECT_EQ(CanonicalAccountPair(9, 9), (Pair{9u, 9u}));

  constexpr trading::AccountId kMax = std::numeric_limits<trading::AccountId>::max();
  EXPECT_EQ(CanonicalAccountPair(0, kMax), (Pair{0u, kMax}));
  EXPECT_EQ(CanonicalAccountPair(kMax, 0), (Pair{0u, kMax}));
  EXPECT_EQ(CanonicalAccountPair(kMax, kMax), (Pair{kMax, kMax}));
}

TEST(SurveillanceTypesTest, EventSourceInterfaceIsConsumable) {
  class StubSource final : public surveillance::ISurveillanceEventSource {
   public:
    bool TryNext(SurveillanceEvent& out) override {
      if (sent_) {
        return false;
      }
      out.event_kind = SurveillanceEventKind::kGap;
      out.seq_no = 55;
      sent_ = true;
      return true;
    }

   private:
    bool sent_{false};
  };

  StubSource source;
  SurveillanceEvent event{};
  ASSERT_TRUE(source.TryNext(event));
  EXPECT_EQ(event.event_kind, SurveillanceEventKind::kGap);
  EXPECT_EQ(event.seq_no, 55u);
  EXPECT_FALSE(source.TryNext(event));
}

TEST(SurveillanceTypesTest, SinkReceivesAlertWithSuppressedCount) {
  class MockSink final : public ISurveillanceSink {
   public:
    void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
    std::vector<AlertEvent> alerts;
  };

  MockSink sink;
  AlertEvent alert{};
  alert.alert_id = 123;
  alert.ts_ns = 9'876'543'210;
  alert.rule = RuleKind::kWashTrade;
  alert.severity = Severity::kHigh;
  alert.account_id = 11;
  alert.counterparty_id = 22;
  alert.symbol_id = 3;
  alert.evidence_seq_start = 100;
  alert.evidence_seq_end = 250;
  alert.suppressed_count = 499;
  alert.score = 0.95;
  CopySummary(alert, "wash trade A<->B");

  ISurveillanceSink& iface = sink;
  iface.OnAlert(alert);

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& got = sink.alerts.front();
  EXPECT_EQ(got.alert_id, 123u);
  EXPECT_EQ(got.ts_ns, 9'876'543'210u);
  EXPECT_EQ(got.rule, RuleKind::kWashTrade);
  EXPECT_EQ(got.severity, Severity::kHigh);
  EXPECT_EQ(got.account_id, 11u);
  EXPECT_EQ(got.counterparty_id, 22u);
  EXPECT_EQ(got.symbol_id, 3u);
  EXPECT_EQ(got.evidence_seq_start, 100u);
  EXPECT_EQ(got.evidence_seq_end, 250u);
  EXPECT_EQ(got.suppressed_count, 499u);
  EXPECT_DOUBLE_EQ(got.score, 0.95);
  EXPECT_EQ(std::string_view(got.summary), "wash trade A<->B");
}

}  // namespace
