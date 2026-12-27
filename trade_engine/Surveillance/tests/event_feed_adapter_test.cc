#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "surveillance/event_feed_adapter.h"
#include "surveillance/types.h"

namespace {

using surveillance::AlertEvent;
using surveillance::EventFeedAdapter;
using surveillance::EventFeedAdapterConfig;
using surveillance::FeedReadStatus;
using surveillance::ISurveillanceEventSource;
using surveillance::ISurveillanceSink;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
  std::vector<AlertEvent> alerts;
};

enum class StubReadStatus : std::uint8_t {
  kOk = 0,
  kEmpty = 1,
  kOverrun = 2,
};

// Minimal subscriber mirroring event_bus::ShmSubscriber's read contract:
// TryRead advances read_seq on kOk and may jump it on kOverrun.
class StubSubscriber {
 public:
  [[nodiscard]] bool valid() const noexcept { return valid_; }
  [[nodiscard]] std::uint64_t read_seq() const noexcept { return read_seq_; }

  StubReadStatus TryRead(SurveillanceEvent& out) {
    if (!valid_) {
      return StubReadStatus::kOverrun;
    }
    if (!pending_events_.empty()) {
      out = pending_events_.front();
      pending_events_.erase(pending_events_.begin());
      read_seq_ = out.seq_no;
      return StubReadStatus::kOk;
    }
    if (overrun_to_.has_value()) {
      read_seq_ = *overrun_to_;
      overrun_to_.reset();
      return StubReadStatus::kOverrun;
    }
    return StubReadStatus::kEmpty;
  }

  void set_valid(bool valid) { valid_ = valid; }
  void set_read_seq(std::uint64_t seq) { read_seq_ = seq; }
  void PushEvent(const SurveillanceEvent& event) {
    pending_events_.push_back(event);
  }
  void SimulateOverrunTo(std::uint64_t new_seq) { overrun_to_ = new_seq; }

 private:
  bool valid_{true};
  std::uint64_t read_seq_{0};
  std::vector<SurveillanceEvent> pending_events_;
  std::optional<std::uint64_t> overrun_to_;
};

SurveillanceEvent MakeOrderEvent(SurveillanceEventKind kind,
                                 std::uint64_t seq,
                                 std::uint64_t ts,
                                 trading::OrderId order_id) {
  SurveillanceEvent event{};
  event.event_kind = kind;
  event.seq_no = seq;
  event.event_ts_ns = ts;
  event.order_id = order_id;
  event.account_id = 42;
  return event;
}

class StubSource final : public ISurveillanceEventSource {
 public:
  bool TryNext(SurveillanceEvent& out) override {
    if (next_ >= events.size()) {
      return false;
    }
    out = events[next_++];
    return true;
  }

  std::vector<SurveillanceEvent> events;
  std::size_t next_{0};
};

TEST(EventFeedAdapterTest, TracksActiveOrdersAcrossNewCancelReject) {
  RecordingSink sink;
  EventFeedAdapter adapter({}, &sink);

  EXPECT_FALSE(adapter.in_warmup());
  EXPECT_EQ(adapter.warmup_remaining(), 0u);
  EXPECT_EQ(adapter.active_order_count(), 0u);
  EXPECT_EQ(adapter.next_alert_id(), 1u);

  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 1, 100, 1001));
  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 2, 101, 1002));
  EXPECT_EQ(adapter.active_order_count(), 2u);
  EXPECT_TRUE(adapter.HasActiveOrder(1001));
  EXPECT_TRUE(adapter.HasActiveOrder(1002));

  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderCancel, 3, 102, 1001));
  EXPECT_EQ(adapter.active_order_count(), 1u);
  EXPECT_FALSE(adapter.HasActiveOrder(1001));
  EXPECT_TRUE(adapter.HasActiveOrder(1002));

  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderReject, 4, 103, 1002));
  EXPECT_EQ(adapter.active_order_count(), 0u);
  EXPECT_FALSE(adapter.HasActiveOrder(1002));

  // Duplicate cancel is a harmless no-op.
  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderCancel, 5, 104, 1002));
  EXPECT_EQ(adapter.active_order_count(), 0u);

  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(adapter.total_gaps(), 0u);
  EXPECT_EQ(adapter.total_lost_events(), 0u);
}

TEST(EventFeedAdapterTest, InvalidSubscriberEmitsNothing) {
  RecordingSink sink;
  int gap_callback_calls = 0;
  EventFeedAdapter adapter(
      EventFeedAdapterConfig{.warmup_events_after_gap = 5}, &sink,
      [&](std::uint64_t, std::uint64_t) { ++gap_callback_calls; });

  StubSubscriber sub;
  sub.set_valid(false);
  sub.set_read_seq(10);

  SurveillanceEvent out{};
  out.event_kind = SurveillanceEventKind::kOrderNew;
  out.seq_no = 777;
  out.seq_end = 888;

  EXPECT_EQ(adapter.PollSubscriber(sub, out, 500), FeedReadStatus::kEmpty);
  EXPECT_EQ(out.event_kind, SurveillanceEventKind::kOrderNew);
  EXPECT_EQ(out.seq_no, 777u);
  EXPECT_EQ(out.seq_end, 888u);
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(gap_callback_calls, 0);
  EXPECT_EQ(adapter.total_gaps(), 0u);
  EXPECT_EQ(adapter.total_lost_events(), 0u);
  EXPECT_FALSE(adapter.in_warmup());
}

TEST(EventFeedAdapterTest, SimulatedRingOverwriteReportsExactGapAndClearsGhosts) {
  RecordingSink sink;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> gaps;
  EventFeedAdapter adapter(
      EventFeedAdapterConfig{.warmup_events_after_gap = 3}, &sink,
      [&](std::uint64_t start, std::uint64_t end) { gaps.emplace_back(start, end); });

  // Seed some live orders that would become ghosts after missed cancels.
  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 6, 10, 501));
  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 9, 20, 502));
  ASSERT_EQ(adapter.active_order_count(), 2u);

  StubSubscriber sub;
  sub.set_read_seq(10);
  sub.SimulateOverrunTo(25);

  SurveillanceEvent out{};
  constexpr std::uint64_t kGapTs = 9'999;
  EXPECT_EQ(adapter.PollSubscriber(sub, out, kGapTs),
            FeedReadStatus::kOverrun);

  EXPECT_EQ(out.event_kind, SurveillanceEventKind::kGap);
  EXPECT_EQ(out.seq_no, 11u);
  EXPECT_EQ(out.seq_end, 25u);
  EXPECT_EQ(out.event_ts_ns, kGapTs);
  EXPECT_EQ(out.account_id, 0u);

  ASSERT_EQ(sink.alerts.size(), 1u);
  const AlertEvent& alert = sink.alerts.front();
  EXPECT_EQ(alert.alert_id, 1u);
  EXPECT_EQ(alert.ts_ns, kGapTs);
  EXPECT_EQ(alert.rule, RuleKind::kSurveillanceGap);
  EXPECT_EQ(alert.severity, Severity::kHigh);
  EXPECT_EQ(alert.account_id, 0u);
  EXPECT_EQ(alert.evidence_seq_start, 11u);
  EXPECT_EQ(alert.evidence_seq_end, 25u);
  EXPECT_FALSE(std::string_view(alert.summary).empty());

  ASSERT_EQ(gaps.size(), 1u);
  EXPECT_EQ(gaps.front().first, 11u);
  EXPECT_EQ(gaps.front().second, 25u);

  EXPECT_EQ(adapter.total_gaps(), 1u);
  EXPECT_EQ(adapter.total_lost_events(), 15u);
  EXPECT_EQ(adapter.last_gap_start(), 11u);
  EXPECT_EQ(adapter.last_gap_end(), 25u);
  EXPECT_EQ(adapter.next_alert_id(), 2u);

  // Tainted active orders must be cleared so missed cancels cannot surface
  // as ghost orders later.
  EXPECT_EQ(adapter.active_order_count(), 0u);
  EXPECT_FALSE(adapter.HasActiveOrder(501));
  EXPECT_FALSE(adapter.HasActiveOrder(502));

  // Warmup countdown consumes post-gap events.
  EXPECT_TRUE(adapter.in_warmup());
  EXPECT_EQ(adapter.warmup_remaining(), 3u);

  sub.PushEvent(MakeOrderEvent(SurveillanceEventKind::kOrderNew, 26, 30, 601));
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 0), FeedReadStatus::kOk);
  EXPECT_TRUE(adapter.in_warmup());
  EXPECT_EQ(adapter.warmup_remaining(), 2u);
  EXPECT_EQ(adapter.active_order_count(), 1u);

  sub.PushEvent(MakeOrderEvent(SurveillanceEventKind::kOrderCancel, 27, 31, 601));
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 0), FeedReadStatus::kOk);
  EXPECT_EQ(adapter.warmup_remaining(), 1u);

  sub.PushEvent(MakeOrderEvent(SurveillanceEventKind::kTrade, 28, 32, 601));
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 0), FeedReadStatus::kOk);
  EXPECT_EQ(adapter.warmup_remaining(), 0u);
  EXPECT_FALSE(adapter.in_warmup());

  // Additional events after warmup do not underflow the counter.
  sub.PushEvent(MakeOrderEvent(SurveillanceEventKind::kBookTop, 29, 33, 0));
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 0), FeedReadStatus::kOk);
  EXPECT_EQ(adapter.warmup_remaining(), 0u);
  EXPECT_FALSE(adapter.in_warmup());
}

TEST(EventFeedAdapterTest, OverrunWithoutSequenceAdvanceProducesNoGap) {
  RecordingSink sink;
  int gap_callback_calls = 0;
  EventFeedAdapter adapter(
      EventFeedAdapterConfig{.warmup_events_after_gap = 2}, &sink,
      [&](std::uint64_t, std::uint64_t) { ++gap_callback_calls; });

  StubSubscriber sub;
  sub.set_read_seq(50);

  SurveillanceEvent out{};
  out.event_kind = SurveillanceEventKind::kOrderNew;
  out.seq_no = 123;
  out.seq_end = 456;

  // new_seq < prev_seq.
  sub.SimulateOverrunTo(40);
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 1000),
            FeedReadStatus::kOverrun);
  EXPECT_EQ(out.event_kind, SurveillanceEventKind::kOrderNew);
  EXPECT_EQ(out.seq_no, 123u);
  EXPECT_EQ(out.seq_end, 456u);
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(gap_callback_calls, 0);
  EXPECT_EQ(adapter.total_gaps(), 0u);
  EXPECT_EQ(adapter.total_lost_events(), 0u);
  EXPECT_FALSE(adapter.in_warmup());

  // new_seq == prev_seq.
  sub.set_read_seq(75);
  sub.SimulateOverrunTo(75);
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 1001),
            FeedReadStatus::kOverrun);
  EXPECT_EQ(out.seq_no, 123u);
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(gap_callback_calls, 0);
  EXPECT_EQ(adapter.total_gaps(), 0u);
  EXPECT_EQ(adapter.total_lost_events(), 0u);

  // Direct ReportOverrun guard also ignores non-advancing calls.
  adapter.ReportOverrun(80, 80, 1002);
  adapter.ReportOverrun(90, 85, 1003);
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(gap_callback_calls, 0);
  EXPECT_EQ(adapter.total_gaps(), 0u);
}

TEST(EventFeedAdapterTest, PollSourceFeedsNormalAndGapEvents) {
  RecordingSink sink;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> gaps;
  EventFeedAdapter adapter(
      EventFeedAdapterConfig{.warmup_events_after_gap = 1}, &sink,
      [&](std::uint64_t start, std::uint64_t end) { gaps.emplace_back(start, end); });

  StubSource source;
  source.events.push_back(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 1, 100, 901));
  SurveillanceEvent gap{};
  gap.event_kind = SurveillanceEventKind::kGap;
  gap.seq_no = 5;
  gap.seq_end = 9;
  gap.event_ts_ns = 555;
  source.events.push_back(gap);
  source.events.push_back(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 10, 600, 902));

  SurveillanceEvent out{};
  EXPECT_TRUE(adapter.PollSource(source, out));
  EXPECT_EQ(adapter.active_order_count(), 1u);
  EXPECT_TRUE(adapter.HasActiveOrder(901));

  EXPECT_TRUE(adapter.PollSource(source, out));
  EXPECT_EQ(out.event_kind, SurveillanceEventKind::kGap);
  EXPECT_EQ(adapter.total_gaps(), 1u);
  EXPECT_EQ(adapter.total_lost_events(), 5u);
  EXPECT_EQ(adapter.last_gap_start(), 5u);
  EXPECT_EQ(adapter.last_gap_end(), 9u);
  EXPECT_EQ(adapter.active_order_count(), 0u);
  EXPECT_FALSE(adapter.HasActiveOrder(901));
  EXPECT_TRUE(adapter.in_warmup());

  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts.front().rule, RuleKind::kSurveillanceGap);
  EXPECT_EQ(sink.alerts.front().evidence_seq_start, 5u);
  EXPECT_EQ(sink.alerts.front().evidence_seq_end, 9u);
  EXPECT_EQ(sink.alerts.front().ts_ns, 555u);

  ASSERT_EQ(gaps.size(), 1u);
  EXPECT_EQ(gaps.front().first, 5u);
  EXPECT_EQ(gaps.front().second, 9u);
  EXPECT_EQ(gaps.front().first - 1, 4u);

  EXPECT_TRUE(adapter.PollSource(source, out));
  EXPECT_EQ(adapter.active_order_count(), 1u);
  EXPECT_TRUE(adapter.HasActiveOrder(902));
  EXPECT_FALSE(adapter.in_warmup());

  EXPECT_FALSE(adapter.PollSource(source, out));

  // Malformed gap events are ignored.
  SurveillanceEvent bad_gap_zero{};
  bad_gap_zero.event_kind = SurveillanceEventKind::kGap;
  bad_gap_zero.seq_no = 0;
  bad_gap_zero.seq_end = 3;
  adapter.ProcessEvent(bad_gap_zero);

  SurveillanceEvent bad_gap_inverted{};
  bad_gap_inverted.event_kind = SurveillanceEventKind::kGap;
  bad_gap_inverted.seq_no = 20;
  bad_gap_inverted.seq_end = 19;
  adapter.ProcessEvent(bad_gap_inverted);

  EXPECT_EQ(adapter.total_gaps(), 1u);
  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(gaps.size(), 1u);
}

TEST(EventFeedAdapterTest, ProcessEventGapWithEqualBoundsIsReported) {
  RecordingSink sink;
  EventFeedAdapter adapter({}, &sink);

  SurveillanceEvent gap{};
  gap.event_kind = SurveillanceEventKind::kGap;
  gap.seq_no = 10;
  gap.seq_end = 10;
  gap.event_ts_ns = 777;
  adapter.ProcessEvent(gap);

  EXPECT_EQ(adapter.total_gaps(), 1u);
  EXPECT_EQ(adapter.total_lost_events(), 1u);
  EXPECT_EQ(adapter.last_gap_start(), 10u);
  EXPECT_EQ(adapter.last_gap_end(), 10u);
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts.front().evidence_seq_start, 10u);
  EXPECT_EQ(sink.alerts.front().evidence_seq_end, 10u);
  EXPECT_FALSE(adapter.in_warmup());
}

TEST(EventFeedAdapterTest, MaxActiveOrdersCapIsRespected) {
  EventFeedAdapterConfig config;
  config.max_active_orders = 3;
  EventFeedAdapter adapter(config);

  for (trading::OrderId id = 1; id <= 4; ++id) {
    adapter.ProcessEvent(
        MakeOrderEvent(SurveillanceEventKind::kOrderNew, id, id, id));
  }
  EXPECT_EQ(adapter.active_order_count(), 3u);
  EXPECT_FALSE(adapter.HasActiveOrder(1));
  EXPECT_TRUE(adapter.HasActiveOrder(2));
  EXPECT_TRUE(adapter.HasActiveOrder(3));
  EXPECT_TRUE(adapter.HasActiveOrder(4));

  // Re-inserting an existing order does not consume extra capacity.
  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 5, 5, 2));
  EXPECT_EQ(adapter.active_order_count(), 3u);
  EXPECT_TRUE(adapter.HasActiveOrder(2));

  // Cancel frees capacity and the next insert evicts the oldest remaining.
  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderCancel, 6, 6, 3));
  EXPECT_EQ(adapter.active_order_count(), 2u);
  adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 7, 7, 5));
  EXPECT_EQ(adapter.active_order_count(), 3u);
  EXPECT_TRUE(adapter.HasActiveOrder(2));
  EXPECT_FALSE(adapter.HasActiveOrder(3));
  EXPECT_TRUE(adapter.HasActiveOrder(4));
  EXPECT_TRUE(adapter.HasActiveOrder(5));

  // Zero cap disables tracking without crashing.
  EventFeedAdapterConfig zero_config;
  zero_config.max_active_orders = 0;
  EventFeedAdapter zero_adapter(zero_config);
  zero_adapter.ProcessEvent(
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 1, 1, 1));
  EXPECT_EQ(zero_adapter.active_order_count(), 0u);
  EXPECT_FALSE(zero_adapter.HasActiveOrder(1));
}

TEST(EventFeedAdapterTest, PollSubscriberReturnsEmptyWhenNoEvents) {
  EventFeedAdapter adapter;
  StubSubscriber sub;
  sub.set_read_seq(3);

  SurveillanceEvent out{};
  EXPECT_EQ(adapter.PollSubscriber(sub, out), FeedReadStatus::kEmpty);
  EXPECT_EQ(adapter.active_order_count(), 0u);
  EXPECT_FALSE(adapter.in_warmup());
}

TEST(EventFeedAdapterTest, PollSubscriberFeedsOkEventsThroughProcessEvent) {
  EventFeedAdapter adapter;
  StubSubscriber sub;
  sub.set_read_seq(0);

  SurveillanceEvent event =
      MakeOrderEvent(SurveillanceEventKind::kOrderNew, 1, 10, 77);
  sub.PushEvent(event);

  SurveillanceEvent out{};
  EXPECT_EQ(adapter.PollSubscriber(sub, out), FeedReadStatus::kOk);
  EXPECT_EQ(out.order_id, 77u);
  EXPECT_TRUE(adapter.HasActiveOrder(77));
  EXPECT_EQ(adapter.active_order_count(), 1u);
  EXPECT_EQ(sub.read_seq(), 1u);
}

TEST(EventFeedAdapterTest, MultipleSequentialGapsResetWarmupAndIncrementAlertIds) {
  RecordingSink sink;
  EventFeedAdapter adapter(
      EventFeedAdapterConfig{.warmup_events_after_gap = 2}, &sink);

  StubSubscriber sub;
  sub.set_valid(true);
  sub.set_read_seq(10);
  sub.SimulateOverrunTo(15);

  SurveillanceEvent out{};
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 100), FeedReadStatus::kOverrun);
  EXPECT_EQ(adapter.total_gaps(), 1u);
  EXPECT_EQ(adapter.total_lost_events(), 5u);
  EXPECT_EQ(adapter.warmup_remaining(), 2u);
  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].alert_id, 1u);

  // Consume one post-gap event, then hit another overrun.
  sub.PushEvent(MakeOrderEvent(SurveillanceEventKind::kOrderNew, 16, 101, 1));
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 0), FeedReadStatus::kOk);
  EXPECT_EQ(adapter.warmup_remaining(), 1u);

  sub.set_read_seq(16);
  sub.SimulateOverrunTo(20);
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 200), FeedReadStatus::kOverrun);
  // Gap is [17, 20] -> 4 lost events; warmup resets back to 2.
  EXPECT_EQ(adapter.total_gaps(), 2u);
  EXPECT_EQ(adapter.total_lost_events(), 9u);
  EXPECT_EQ(adapter.last_gap_start(), 17u);
  EXPECT_EQ(adapter.last_gap_end(), 20u);
  EXPECT_EQ(adapter.warmup_remaining(), 2u);
  EXPECT_EQ(adapter.active_order_count(), 0u);
  ASSERT_EQ(sink.alerts.size(), 2u);
  EXPECT_EQ(sink.alerts[1].alert_id, 2u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_start, 17u);
  EXPECT_EQ(sink.alerts[1].evidence_seq_end, 20u);
  EXPECT_EQ(adapter.next_alert_id(), 3u);
}

TEST(EventFeedAdapterTest, OverrunAtMaxSequenceDoesNotWrapOrInvert) {
  RecordingSink sink;
  int gap_callback_calls = 0;
  EventFeedAdapter adapter(
      EventFeedAdapterConfig{.warmup_events_after_gap = 1}, &sink,
      [&](std::uint64_t, std::uint64_t) { ++gap_callback_calls; });

  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  StubSubscriber sub;
  sub.set_read_seq(kMax);
  // new_seq == prev_seq + 1 would wrap to 0 in uint64_t.
  sub.SimulateOverrunTo(0);

  SurveillanceEvent out{};
  out.event_kind = SurveillanceEventKind::kOrderNew;
  out.seq_no = 123;
  out.seq_end = 456;
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 300), FeedReadStatus::kOverrun);
  EXPECT_EQ(out.event_kind, SurveillanceEventKind::kOrderNew);
  EXPECT_EQ(out.seq_no, 123u);
  EXPECT_EQ(out.seq_end, 456u);
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(gap_callback_calls, 0);
  EXPECT_EQ(adapter.total_gaps(), 0u);
  EXPECT_EQ(adapter.total_lost_events(), 0u);

  // Largest representable valid gap [kMax, kMax].
  sub.set_read_seq(kMax - 1);
  sub.SimulateOverrunTo(kMax);
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 301), FeedReadStatus::kOverrun);
  EXPECT_EQ(out.event_kind, SurveillanceEventKind::kGap);
  EXPECT_EQ(out.seq_no, kMax);
  EXPECT_EQ(out.seq_end, kMax);
  EXPECT_EQ(adapter.total_gaps(), 1u);
  EXPECT_EQ(adapter.total_lost_events(), 1u);
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts.front().evidence_seq_start, kMax);
  EXPECT_EQ(sink.alerts.front().evidence_seq_end, kMax);
}

TEST(EventFeedAdapterTest, OverrunWithoutSinkOrCallbackStillUpdatesAccounting) {
  EventFeedAdapter adapter(
      EventFeedAdapterConfig{.warmup_events_after_gap = 2});
  StubSubscriber sub;
  sub.set_read_seq(5);
  sub.SimulateOverrunTo(9);

  SurveillanceEvent out{};
  EXPECT_EQ(adapter.PollSubscriber(sub, out, 400), FeedReadStatus::kOverrun);
  EXPECT_EQ(out.event_kind, SurveillanceEventKind::kGap);
  EXPECT_EQ(out.seq_no, 6u);
  EXPECT_EQ(out.seq_end, 9u);
  EXPECT_EQ(adapter.total_gaps(), 1u);
  EXPECT_EQ(adapter.total_lost_events(), 4u);
  EXPECT_EQ(adapter.last_gap_start(), 6u);
  EXPECT_EQ(adapter.last_gap_end(), 9u);
  EXPECT_TRUE(adapter.in_warmup());
  EXPECT_EQ(adapter.warmup_remaining(), 2u);
  EXPECT_EQ(adapter.next_alert_id(), 1u);
}

}  // namespace
