#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <unordered_map>

#include "surveillance/event_adapter.h"
#include "surveillance/types.h"

#ifdef SURVEILLANCE_ENABLE_EVENT_BUS
#include "event_bus/shm_channel.h"
#endif

namespace surveillance {

enum class FeedReadStatus : std::uint8_t {
  kOk,
  kEmpty,
  kOverrun,
};

struct EventFeedAdapterConfig {
  // Number of post-gap events that must be observed before warmup completes.
  std::uint64_t warmup_events_after_gap{0};
  // Hard bound on tracked active orders so memory cannot grow unbounded.
  std::size_t max_active_orders{65536};
};

using GapCallback =
    std::function<void(std::uint64_t gap_start, std::uint64_t gap_end)>;

namespace detail {

template <typename StatusT>
constexpr FeedReadStatus MapReadStatus(StatusT status) noexcept {
  switch (status) {
    case StatusT::kOk:
      return FeedReadStatus::kOk;
    case StatusT::kEmpty:
      return FeedReadStatus::kEmpty;
    case StatusT::kOverrun:
      return FeedReadStatus::kOverrun;
  }
  return FeedReadStatus::kEmpty;
}

#ifdef SURVEILLANCE_ENABLE_EVENT_BUS
constexpr FeedReadStatus MapReadStatus(event_bus::ReadStatus status) noexcept {
  switch (status) {
    case event_bus::ReadStatus::kOk:
      return FeedReadStatus::kOk;
    case event_bus::ReadStatus::kEmpty:
      return FeedReadStatus::kEmpty;
    case event_bus::ReadStatus::kOverrun:
      return FeedReadStatus::kOverrun;
  }
  return FeedReadStatus::kEmpty;
}
#endif

}  // namespace detail

// Read-only feed adapter that detects sequence gaps and discards tainted
// active-order state before re-warming detectors.
class EventFeedAdapter {
 public:
  explicit EventFeedAdapter(EventFeedAdapterConfig config = {},
                            ISurveillanceSink* gap_alert_sink = nullptr,
                            GapCallback on_gap = {});

  // Tracks active orders on kOrderNew, removes them on cancel/reject, handles
  // kGap events with seq_no > 0 and seq_end >= seq_no, and advances the
  // post-gap warmup countdown on non-gap events.
  void ProcessEvent(const SurveillanceEvent& event);

  // Overrun gap: emits a [prev_seq + 1, new_seq] gap only when new_seq > prev_seq.
  void ReportOverrun(std::uint64_t prev_seq, std::uint64_t new_seq,
                     std::uint64_t ts_ns = 0);

  // Pulls one event from a read-only source and feeds it to ProcessEvent.
  bool PollSource(ISurveillanceEventSource& source, SurveillanceEvent& out);

  // Mandatory protocol: validate the subscriber first, cache prev_seq before
  // TryRead, then emit a precise [prev_seq + 1, new_seq] gap on kOverrun.
  // When returning kOverrun with a populated kGap event in `out`, the gap has
  // already been recorded and reported via ReportOverrun; callers must NOT
  // feed that kGap event back into ProcessEvent(out).
  template <typename SubscriberT>
  FeedReadStatus PollSubscriber(SubscriberT& sub, SurveillanceEvent& out,
                                std::uint64_t gap_ts_ns = 0) {
    if (!sub.valid()) {
      return FeedReadStatus::kEmpty;
    }

    const std::uint64_t prev_seq =
        static_cast<std::uint64_t>(sub.read_seq());
    const FeedReadStatus status = detail::MapReadStatus(sub.TryRead(out));

    if (status == FeedReadStatus::kOk) {
      ProcessEvent(out);
      return FeedReadStatus::kOk;
    }
    if (status == FeedReadStatus::kEmpty) {
      return FeedReadStatus::kEmpty;
    }

    const std::uint64_t new_seq =
        static_cast<std::uint64_t>(sub.read_seq());
    if (new_seq <= prev_seq) {
      // Non-advancing overrun: never emit an inverted gap range or alert.
      // The caller may retry; `out` is left untouched.
      return FeedReadStatus::kOverrun;
    }

    out = SurveillanceEvent{};
    out.event_ts_ns = gap_ts_ns;
    out.seq_no = prev_seq + 1;
    out.seq_end = new_seq;
    out.event_kind = SurveillanceEventKind::kGap;
    out.account_id = 0;
    ReportOverrun(prev_seq, new_seq, gap_ts_ns);
    return FeedReadStatus::kOverrun;
  }

  [[nodiscard]] bool in_warmup() const noexcept {
    return warmup_remaining_ > 0;
  }

  [[nodiscard]] std::uint64_t warmup_remaining() const noexcept {
    return warmup_remaining_;
  }

  [[nodiscard]] std::size_t active_order_count() const noexcept {
    return active_order_index_.size();
  }

  [[nodiscard]] bool HasActiveOrder(trading::OrderId order_id) const noexcept;

  [[nodiscard]] std::uint64_t total_gaps() const noexcept {
    return total_gaps_;
  }

  [[nodiscard]] std::uint64_t total_lost_events() const noexcept {
    return total_lost_events_;
  }

  [[nodiscard]] std::uint64_t last_gap_start() const noexcept {
    return last_gap_start_;
  }

  [[nodiscard]] std::uint64_t last_gap_end() const noexcept {
    return last_gap_end_;
  }

  // Next monotonic alert id that will be assigned to an emitted gap alert.
  [[nodiscard]] std::uint64_t next_alert_id() const noexcept {
    return next_alert_id_;
  }

 private:
  void TrackActiveOrder(trading::OrderId order_id);
  void RemoveActiveOrder(trading::OrderId order_id);
  void ClearActiveOrders();

  EventFeedAdapterConfig config_;
  ISurveillanceSink* gap_alert_sink_{nullptr};
  GapCallback on_gap_;

  std::list<trading::OrderId> active_order_fifo_;
  std::unordered_map<trading::OrderId,
                     std::list<trading::OrderId>::iterator>
      active_order_index_;

  std::uint64_t warmup_remaining_{0};
  std::uint64_t total_gaps_{0};
  std::uint64_t total_lost_events_{0};
  std::uint64_t last_gap_start_{0};
  std::uint64_t last_gap_end_{0};
  std::uint64_t next_alert_id_{1};
};

}  // namespace surveillance
