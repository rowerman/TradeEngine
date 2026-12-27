#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "surveillance/alert_dispatcher.h"
#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertDispatcher;
using surveillance::AlertDispatcherConfig;
using surveillance::AlertEvent;
using surveillance::CopySummary;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::Severity;

constexpr std::uint64_t kSecond = 1'000'000'000ULL;

class RecordingSink : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }

  std::vector<AlertEvent> alerts;
};

AlertEvent MakeAlert(RuleKind rule, trading::AccountId account,
                     trading::AccountId counterparty,
                     trading::SymbolId symbol, std::uint64_t ts_ns,
                     std::uint64_t seq_start = 1,
                     std::uint64_t seq_end = 1) {
  AlertEvent alert{};
  alert.ts_ns = ts_ns;
  alert.rule = rule;
  alert.severity = Severity::kMedium;
  alert.account_id = account;
  alert.counterparty_id = counterparty;
  alert.symbol_id = symbol;
  alert.evidence_seq_start = seq_start;
  alert.evidence_seq_end = seq_end;
  alert.score = 1.0;
  CopySummary(alert, "test-alert");
  return alert;
}

TEST(AlertDispatcherTest, FirstAlertPassesThroughWithZeroSuppressedCount) {
  RecordingSink sink;
  AlertDispatcher dispatcher(sink, AlertDispatcherConfig{});

  AlertEvent alert =
      MakeAlert(RuleKind::kSpoofing, 11, 22, 7, 12345, 100, 105);
  alert.alert_id = 77;
  alert.severity = Severity::kHigh;
  alert.score = 3.5;
  CopySummary(alert, "spoofing detected");

  dispatcher.OnAlert(alert);

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& emitted = sink.alerts[0];
  EXPECT_EQ(emitted.alert_id, 77u);
  EXPECT_EQ(emitted.ts_ns, 12345u);
  EXPECT_EQ(emitted.rule, RuleKind::kSpoofing);
  EXPECT_EQ(emitted.severity, Severity::kHigh);
  EXPECT_EQ(emitted.account_id, 11u);
  EXPECT_EQ(emitted.counterparty_id, 22u);
  EXPECT_EQ(emitted.symbol_id, 7u);
  EXPECT_EQ(emitted.evidence_seq_start, 100u);
  EXPECT_EQ(emitted.evidence_seq_end, 105u);
  EXPECT_EQ(emitted.suppressed_count, 0u);
  EXPECT_DOUBLE_EQ(emitted.score, 3.5);
  EXPECT_STREQ(emitted.summary, "spoofing detected");
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 1u);
}

TEST(AlertDispatcherTest, FiveHundredViolationsProduceExactSuppressedCount) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  constexpr int kViolations = 500;
  for (int i = 0; i < kViolations; ++i) {
    AlertEvent alert = MakeAlert(
        RuleKind::kSpoofing, 1, 2, 3, 1000 + static_cast<std::uint64_t>(i),
        static_cast<std::uint64_t>(i + 1),
        static_cast<std::uint64_t>(i + 1));
    dispatcher.OnAlert(alert);
  }

  // Only the first violation is emitted immediately.
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].suppressed_count, 0u);

  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 2u);
  const AlertEvent& summary = sink.alerts[1];
  EXPECT_EQ(summary.suppressed_count, 499u);
  EXPECT_EQ(summary.rule, RuleKind::kSpoofing);
  EXPECT_EQ(summary.account_id, 1u);
  EXPECT_EQ(summary.counterparty_id, 2u);
  EXPECT_EQ(summary.symbol_id, 3u);
  EXPECT_EQ(summary.evidence_seq_start, 2u);
  EXPECT_EQ(summary.evidence_seq_end, 500u);
  EXPECT_EQ(summary.ts_ns, 1000u + 499u);
  EXPECT_NE(std::string(summary.summary).find("[suppressed=499]"),
            std::string::npos);

  // Repeated Flush() is idempotent and emits nothing.
  dispatcher.Flush();
  EXPECT_EQ(sink.alerts.size(), 2u);
}

TEST(AlertDispatcherTest, NextAlertAfterCooldownCarriesSuppressedCountAndResets) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  const std::uint64_t start = 10 * kSecond;
  // First immediate + 499 suppressed = 500 violations in [start, start+1s).
  for (int i = 0; i < 500; ++i) {
    dispatcher.OnAlert(MakeAlert(
        RuleKind::kMomentumIgnition, 5, 0, 9,
        start + static_cast<std::uint64_t>(i) * 1'000'000ULL,
        static_cast<std::uint64_t>(i + 1),
        static_cast<std::uint64_t>(i + 1)));
  }
  ASSERT_EQ(sink.alerts.size(), 1u);

  // Exactly at last_emit_ts_ns + cooldown_ns the cooldown has expired.
  const std::uint64_t boundary = start + kSecond;
  dispatcher.OnAlert(MakeAlert(RuleKind::kMomentumIgnition, 5, 0, 9, boundary,
                               1000, 1000));
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].suppressed_count, 499u);
  EXPECT_EQ(sink.alerts[1].ts_ns, boundary);
  EXPECT_EQ(sink.alerts[1].evidence_seq_start, 1000u);

  // Counter resets; a new suppression cycle accumulates independently.
  dispatcher.OnAlert(MakeAlert(RuleKind::kMomentumIgnition, 5, 0, 9,
                               boundary + 1, 1001, 1001));
  ASSERT_EQ(sink.alerts.size(), 2u);
  dispatcher.OnAlert(MakeAlert(RuleKind::kMomentumIgnition, 5, 0, 9,
                               boundary + kSecond, 1002, 1002));
  ASSERT_EQ(sink.alerts.size(), 3u);
  EXPECT_EQ(sink.alerts[2].suppressed_count, 1u);

  dispatcher.Flush();
  EXPECT_EQ(sink.alerts.size(), 3u);
}

TEST(AlertDispatcherTest, WashTradeCanonicalPairSharesCooldownKey) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  constexpr trading::AccountId kA = 10;
  constexpr trading::AccountId kB = 20;
  constexpr trading::SymbolId kSym = 9;

  dispatcher.OnAlert(
      MakeAlert(RuleKind::kWashTrade, kA, kB, kSym, 100, 1, 1));
  ASSERT_EQ(sink.alerts.size(), 1u);

  // Reverse orientation must share the same canonical cooldown bucket.
  dispatcher.OnAlert(
      MakeAlert(RuleKind::kWashTrade, kB, kA, kSym, 150, 2, 2));
  EXPECT_EQ(sink.alerts.size(), 1u);

  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 2u);
  const AlertEvent& summary = sink.alerts[1];
  EXPECT_EQ(summary.suppressed_count, 1u);
  EXPECT_EQ(summary.rule, RuleKind::kWashTrade);
  EXPECT_EQ(summary.account_id, kA);
  EXPECT_EQ(summary.counterparty_id, kB);
  EXPECT_EQ(summary.symbol_id, kSym);
  EXPECT_EQ(summary.evidence_seq_start, 2u);
  EXPECT_EQ(summary.evidence_seq_end, 2u);
}

TEST(AlertDispatcherTest, WashTradeDifferentCounterpartiesDoNotSuppress) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  constexpr trading::AccountId kA = 10;
  constexpr trading::AccountId kB = 20;
  constexpr trading::AccountId kC = 30;
  constexpr trading::SymbolId kSym = 9;

  dispatcher.OnAlert(MakeAlert(RuleKind::kWashTrade, kA, kB, kSym, 100));
  dispatcher.OnAlert(MakeAlert(RuleKind::kWashTrade, kA, kC, kSym, 110));
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[0].suppressed_count, 0u);
  EXPECT_EQ(sink.alerts[1].suppressed_count, 0u);
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 2u);

  // Reverse orientations suppress within their own canonical pairs only.
  dispatcher.OnAlert(MakeAlert(RuleKind::kWashTrade, kC, kA, kSym, 120));
  dispatcher.OnAlert(MakeAlert(RuleKind::kWashTrade, kB, kA, kSym, 130));
  ASSERT_EQ(sink.alerts.size(), 2u);

  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 4u);
  bool saw_ab = false;
  bool saw_ac = false;
  for (std::size_t i = 2; i < sink.alerts.size(); ++i) {
    const AlertEvent& summary = sink.alerts[i];
    EXPECT_EQ(summary.rule, RuleKind::kWashTrade);
    EXPECT_EQ(summary.suppressed_count, 1u);
    EXPECT_EQ(summary.symbol_id, kSym);
    if (summary.account_id == kA && summary.counterparty_id == kB) {
      saw_ab = true;
    }
    if (summary.account_id == kA && summary.counterparty_id == kC) {
      saw_ac = true;
    }
  }
  EXPECT_TRUE(saw_ab);
  EXPECT_TRUE(saw_ac);
}

TEST(AlertDispatcherTest, DifferentRulesAccountsCounterpartiesAndSymbolsIsolate) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  const std::uint64_t ts = 500;
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, ts));
  // Different rule.
  dispatcher.OnAlert(MakeAlert(RuleKind::kLayering, 1, 2, 3, ts));
  // Different account.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 2, 2, 3, ts));
  // Different counterparty.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 3, 3, ts));
  // Different symbol.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 4, ts));
  ASSERT_EQ(sink.alerts.size(), 5u);
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 5u);

  // Exact duplicate key is suppressed.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, ts + 1));
  EXPECT_EQ(sink.alerts.size(), 5u);

  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 6u);
  EXPECT_EQ(sink.alerts[5].suppressed_count, 1u);
  EXPECT_EQ(sink.alerts[5].rule, RuleKind::kSpoofing);
  EXPECT_EQ(sink.alerts[5].account_id, 1u);
  EXPECT_EQ(sink.alerts[5].counterparty_id, 2u);
  EXPECT_EQ(sink.alerts[5].symbol_id, 3u);
}

TEST(AlertDispatcherTest, SurveillanceGapIsNeverSuppressed) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  for (int i = 0; i < 5; ++i) {
    AlertEvent gap =
        MakeAlert(RuleKind::kSurveillanceGap, 0, 0, 0, 1000, 10, 20);
    gap.suppressed_count = 0;
    dispatcher.OnAlert(gap);
  }

  ASSERT_EQ(sink.alerts.size(), 5u);
  for (const auto& alert : sink.alerts) {
    EXPECT_EQ(alert.rule, RuleKind::kSurveillanceGap);
    EXPECT_EQ(alert.suppressed_count, 0u);
    EXPECT_EQ(alert.evidence_seq_start, 10u);
    EXPECT_EQ(alert.evidence_seq_end, 20u);
  }
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 0u);

  dispatcher.Flush();
  EXPECT_EQ(sink.alerts.size(), 5u);
}

TEST(AlertDispatcherTest, ZeroMaxCooldownEntriesForwardsAllAlerts) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  config.max_cooldown_entries = 0;
  AlertDispatcher dispatcher(sink, config);

  for (int i = 0; i < 10; ++i) {
    dispatcher.OnAlert(
        MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 100 + static_cast<std::uint64_t>(i)));
  }
  ASSERT_EQ(sink.alerts.size(), 10u);
  for (const auto& alert : sink.alerts) {
    EXPECT_EQ(alert.suppressed_count, 0u);
  }
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 0u);

  dispatcher.Flush();
  EXPECT_EQ(sink.alerts.size(), 10u);
}

TEST(AlertDispatcherTest, LruCapEvictsOldestAndFlushesPendingSuppressed) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  config.max_cooldown_entries = 2;
  AlertDispatcher dispatcher(sink, config);

  // A, B inserted at capacity 2; A is LRU.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 0));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 2, 0, 1, 0));
  ASSERT_EQ(sink.alerts.size(), 2u);

  // Suppress A once; touching A makes B the LRU entry.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 1));
  ASSERT_EQ(sink.alerts.size(), 2u);

  // C evicts B (no pending suppressions).
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 3, 0, 1, 2));
  ASSERT_EQ(sink.alerts.size(), 3u);
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 2u);
  EXPECT_EQ(dispatcher.evicted_entry_count(), 1u);
  EXPECT_EQ(dispatcher.evicted_pending_suppressed_count(), 0u);

  // D evicts A, which has pending suppressed_count == 1: a summary for A must
  // be emitted before D's alert so the suppressed count is not lost.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 4, 0, 1, 3));
  ASSERT_EQ(sink.alerts.size(), 5u);
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 2u);
  EXPECT_EQ(dispatcher.evicted_entry_count(), 2u);
  EXPECT_EQ(dispatcher.evicted_pending_suppressed_count(), 1u);

  const AlertEvent& evicted_summary = sink.alerts[3];
  EXPECT_EQ(evicted_summary.rule, RuleKind::kSpoofing);
  EXPECT_EQ(evicted_summary.account_id, 1u);
  EXPECT_EQ(evicted_summary.symbol_id, 1u);
  EXPECT_EQ(evicted_summary.suppressed_count, 1u);
  EXPECT_NE(std::string(evicted_summary.summary).find("[suppressed=1]"),
            std::string::npos);

  const AlertEvent& newest = sink.alerts[4];
  EXPECT_EQ(newest.account_id, 4u);
  EXPECT_EQ(newest.suppressed_count, 0u);

  // Evicted keys are no longer tracked, so A starts a fresh window.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 4));
  ASSERT_EQ(sink.alerts.size(), 6u);
  EXPECT_EQ(sink.alerts[5].account_id, 1u);
  EXPECT_EQ(sink.alerts[5].suppressed_count, 0u);
}

TEST(AlertDispatcherTest, BackwardsTimestampIsSuppressedWithoutUnderflow) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = 100;
  AlertDispatcher dispatcher(sink, config);

  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 1000, 10, 10));
  ASSERT_EQ(sink.alerts.size(), 1u);

  // Backwards timestamps must not wrap around into "expired".
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 500, 11, 11));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 0, 12, 12));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 999, 13, 13));
  EXPECT_EQ(sink.alerts.size(), 1u);

  // last_emit_ts_ns remains 1000; exactly +100ns expires.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 1100, 14, 14));
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].ts_ns, 1100u);
  EXPECT_EQ(sink.alerts[1].suppressed_count, 3u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_start, 14u);
}

TEST(AlertDispatcherTest, BackwardsTimestampFlushSummaryUsesMaxTimestamp) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = 100;
  AlertDispatcher dispatcher(sink, config);

  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 1000, 10, 10));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 400, 11, 11));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 900, 12, 12));

  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].suppressed_count, 2u);
  EXPECT_EQ(sink.alerts[1].ts_ns, 1000u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_start, 11u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_end, 12u);
}

TEST(AlertDispatcherTest, TimestampArithmeticNearUint64MaxIsOverflowSafe) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = 10;
  AlertDispatcher dispatcher(sink, config);

  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  const std::uint64_t start = kMax - 5;

  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, start));
  ASSERT_EQ(sink.alerts.size(), 1u);

  // Naive (last_emit + cooldown) would overflow and look expired.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, kMax - 1));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, kMax));
  EXPECT_EQ(sink.alerts.size(), 1u);

  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].suppressed_count, 2u);
  EXPECT_EQ(sink.alerts[1].ts_ns, kMax);

  // Expiry near the ceiling still works via difference comparison.
  RecordingSink sink2;
  AlertDispatcher dispatcher2(sink2, config);
  dispatcher2.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, kMax - 20));
  dispatcher2.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, kMax - 21));
  ASSERT_EQ(sink2.alerts.size(), 1u);
  dispatcher2.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, kMax));
  ASSERT_EQ(sink2.alerts.size(), 2u);
  EXPECT_EQ(sink2.alerts[1].ts_ns, kMax);
  EXPECT_EQ(sink2.alerts[1].suppressed_count, 1u);
}

TEST(AlertDispatcherTest, PerRuleCooldownOverride) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  config.SetRuleCooldown(RuleKind::kLayering, 100);
  EXPECT_TRUE(config.HasRuleCooldown(RuleKind::kLayering));
  EXPECT_FALSE(config.HasRuleCooldown(RuleKind::kSpoofing));
  EXPECT_EQ(config.CooldownFor(RuleKind::kLayering), 100u);
  EXPECT_EQ(config.CooldownFor(RuleKind::kSpoofing), kSecond);

  AlertDispatcher dispatcher(sink, config);

  dispatcher.OnAlert(MakeAlert(RuleKind::kLayering, 1, 0, 1, 0));
  dispatcher.OnAlert(MakeAlert(RuleKind::kLayering, 1, 0, 1, 50));
  ASSERT_EQ(sink.alerts.size(), 1u);
  dispatcher.OnAlert(MakeAlert(RuleKind::kLayering, 1, 0, 1, 100));
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].suppressed_count, 1u);

  // Default rule still uses the 1s cooldown.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 0));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 100));
  ASSERT_EQ(sink.alerts.size(), 3u);
  EXPECT_EQ(sink.alerts[2].suppressed_count, 0u);

  // A zero per-rule override disables suppression for that rule entirely.
  RecordingSink zero_sink;
  AlertDispatcherConfig zero_config;
  zero_config.default_cooldown_ns = kSecond;
  zero_config.SetRuleCooldown(RuleKind::kSpoofing, 0);
  AlertDispatcher zero_dispatcher(zero_sink, zero_config);
  zero_dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 0));
  zero_dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 0));
  EXPECT_EQ(zero_sink.alerts.size(), 2u);
  EXPECT_EQ(zero_dispatcher.cooldown_entry_count(), 0u);

  config.ClearRuleCooldown(RuleKind::kLayering);
  EXPECT_FALSE(config.HasRuleCooldown(RuleKind::kLayering));
  EXPECT_EQ(config.CooldownFor(RuleKind::kLayering), kSecond);
}

TEST(AlertDispatcherTest, FlushSummaryMergesEvidenceSeverityAndScore) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  AlertEvent first =
      MakeAlert(RuleKind::kAbnormalCancelRatio, 7, 0, 4, 100, 10, 12);
  first.severity = Severity::kLow;
  first.score = 1.0;
  CopySummary(first, "cancel-ratio");
  dispatcher.OnAlert(first);

  AlertEvent second =
      MakeAlert(RuleKind::kAbnormalCancelRatio, 7, 0, 4, 200, 5, 8);
  second.severity = Severity::kHigh;
  second.score = 2.5;
  dispatcher.OnAlert(second);

  AlertEvent third =
      MakeAlert(RuleKind::kAbnormalCancelRatio, 7, 0, 4, 300, 20, 25);
  third.severity = Severity::kMedium;
  third.score = 4.0;
  CopySummary(third, "cancel-ratio");
  dispatcher.OnAlert(third);

  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 2u);
  const AlertEvent& summary = sink.alerts[1];
  EXPECT_EQ(summary.suppressed_count, 2u);
  EXPECT_EQ(summary.evidence_seq_start, 5u);
  EXPECT_EQ(summary.evidence_seq_end, 25u);
  EXPECT_EQ(summary.ts_ns, 300u);
  EXPECT_EQ(summary.severity, Severity::kHigh);
  EXPECT_DOUBLE_EQ(summary.score, 4.0);
  EXPECT_STREQ(summary.summary, "cancel-ratio [suppressed=2]");
}

TEST(AlertDispatcherTest, NullDownstreamSinkIsSafe) {
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(static_cast<ISurveillanceSink*>(nullptr), config);
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 0));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 1));
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 1u);
  dispatcher.Flush();
  dispatcher.Clear();
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 0u);
}

TEST(AlertDispatcherTest, LongBaseSummaryPreservesSuppressedSuffix) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  AlertEvent first = MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 100);
  CopySummary(first, std::string(127, 'x'));
  dispatcher.OnAlert(first);
  AlertEvent second = MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 200);
  CopySummary(second, std::string(127, 'x'));
  dispatcher.OnAlert(second);
  dispatcher.Flush();

  ASSERT_EQ(sink.alerts.size(), 2u);
  const std::string text(sink.alerts[1].summary);
  EXPECT_EQ(text.size(), 127u);
  EXPECT_EQ(text, std::string(112, 'x') + " [suppressed=1]");
}

TEST(AlertDispatcherTest, FlushThenAlertInsideCooldownDoesNotDoubleCount) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 0, 1, 1));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 100, 2, 2));
  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].suppressed_count, 1u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_start, 2u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_end, 2u);

  // Still inside the active cooldown window (t=200 < 1s); the flush reset the
  // pending counter so this alert starts a fresh count of 1, not 2.
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 2, 3, 200, 3, 3));
  ASSERT_EQ(sink.alerts.size(), 2u);
  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 3u);
  EXPECT_EQ(sink.alerts[2].suppressed_count, 1u);
  EXPECT_EQ(sink.alerts[2].evidence_seq_start, 3u);
  EXPECT_EQ(sink.alerts[2].evidence_seq_end, 3u);
  EXPECT_EQ(sink.alerts[2].ts_ns, 200u);
}

TEST(AlertDispatcherTest, WashTradeReverseOrientationSummaryIsCanonical) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  AlertDispatcher dispatcher(sink, config);

  constexpr trading::AccountId kA = 10;
  constexpr trading::AccountId kB = 20;
  static_assert(kB > kA);
  constexpr trading::SymbolId kSym = 9;

  // Start with the higher account as the primary, lower as counterparty.
  dispatcher.OnAlert(MakeAlert(RuleKind::kWashTrade, kB, kA, kSym, 100, 1, 1));
  ASSERT_EQ(sink.alerts.size(), 1u);
  dispatcher.OnAlert(MakeAlert(RuleKind::kWashTrade, kA, kB, kSym, 150, 2, 2));
  EXPECT_EQ(sink.alerts.size(), 1u);

  dispatcher.Flush();
  ASSERT_EQ(sink.alerts.size(), 2u);
  const AlertEvent& summary = sink.alerts[1];
  EXPECT_EQ(summary.rule, RuleKind::kWashTrade);
  EXPECT_EQ(summary.account_id, kA);
  EXPECT_EQ(summary.counterparty_id, kB);
  EXPECT_EQ(summary.suppressed_count, 1u);
}

TEST(AlertDispatcherTest, SurveillanceGapIgnoresExplicitRuleCooldown) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  config.SetRuleCooldown(RuleKind::kSurveillanceGap, 5 * kSecond);
  AlertDispatcher dispatcher(sink, config);

  for (int i = 0; i < 4; ++i) {
    AlertEvent gap =
        MakeAlert(RuleKind::kSurveillanceGap, 0, 0, 0, 1000 + i, 10, 20);
    dispatcher.OnAlert(gap);
  }
  ASSERT_EQ(sink.alerts.size(), 4u);
  for (const auto& alert : sink.alerts) {
    EXPECT_EQ(alert.rule, RuleKind::kSurveillanceGap);
    EXPECT_EQ(alert.suppressed_count, 0u);
  }
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 0u);
  dispatcher.Flush();
  EXPECT_EQ(sink.alerts.size(), 4u);
}

TEST(AlertDispatcherTest, ClearResetsEvictedPendingSuppressedCount) {
  RecordingSink sink;
  AlertDispatcherConfig config;
  config.default_cooldown_ns = kSecond;
  config.max_cooldown_entries = 1;
  AlertDispatcher dispatcher(sink, config);

  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 0));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 1, 0, 1, 1));
  dispatcher.OnAlert(MakeAlert(RuleKind::kSpoofing, 2, 0, 1, 2));
  ASSERT_EQ(dispatcher.evicted_pending_suppressed_count(), 1u);
  EXPECT_EQ(dispatcher.evicted_entry_count(), 1u);

  dispatcher.Clear();
  EXPECT_EQ(dispatcher.evicted_pending_suppressed_count(), 0u);
  EXPECT_EQ(dispatcher.evicted_entry_count(), 0u);
  EXPECT_EQ(dispatcher.cooldown_entry_count(), 0u);
}

}  // namespace
