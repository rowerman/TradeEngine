#include "surveillance/event_feed_adapter.h"

#include <iterator>
#include <limits>
#include <string>
#include <utility>

namespace surveillance {

EventFeedAdapter::EventFeedAdapter(EventFeedAdapterConfig config,
                                   ISurveillanceSink* gap_alert_sink,
                                   GapCallback on_gap)
    : config_(config),
      gap_alert_sink_(gap_alert_sink),
      on_gap_(std::move(on_gap)) {}

void EventFeedAdapter::ProcessEvent(const SurveillanceEvent& event) {
  switch (event.event_kind) {
    case SurveillanceEventKind::kOrderNew:
      TrackActiveOrder(event.order_id);
      if (warmup_remaining_ > 0) {
        --warmup_remaining_;
      }
      break;
    case SurveillanceEventKind::kOrderCancel:
    case SurveillanceEventKind::kOrderReject:
      RemoveActiveOrder(event.order_id);
      if (warmup_remaining_ > 0) {
        --warmup_remaining_;
      }
      break;
    case SurveillanceEventKind::kGap:
      if (event.seq_no > 0 && event.seq_end >= event.seq_no) {
        ReportOverrun(event.seq_no - 1, event.seq_end, event.event_ts_ns);
      }
      break;
    default:
      if (warmup_remaining_ > 0) {
        --warmup_remaining_;
      }
      break;
  }
}

void EventFeedAdapter::ReportOverrun(std::uint64_t prev_seq,
                                     std::uint64_t new_seq,
                                     std::uint64_t ts_ns) {
  if (new_seq <= prev_seq) {
    return;
  }

  const std::uint64_t gap_start = prev_seq + 1;
  const std::uint64_t gap_end = new_seq;

  ClearActiveOrders();
  warmup_remaining_ = config_.warmup_events_after_gap;
  ++total_gaps_;
  const std::uint64_t lost = gap_end - gap_start + 1;
  const std::uint64_t room = std::numeric_limits<std::uint64_t>::max() -
                             total_lost_events_;
  total_lost_events_ += lost < room ? lost : room;
  last_gap_start_ = gap_start;
  last_gap_end_ = gap_end;

  if (gap_alert_sink_ != nullptr) {
    AlertEvent alert{};
    alert.alert_id = next_alert_id_++;
    alert.ts_ns = ts_ns;
    alert.rule = RuleKind::kSurveillanceGap;
    alert.severity = Severity::kHigh;
    alert.account_id = 0;
    alert.evidence_seq_start = gap_start;
    alert.evidence_seq_end = gap_end;
    const std::string summary = "event feed overrun: lost seq [" +
                                std::to_string(gap_start) + ", " +
                                std::to_string(gap_end) + "]";
    CopySummary(alert, summary);
    gap_alert_sink_->OnAlert(alert);
  }

  if (on_gap_) {
    on_gap_(gap_start, gap_end);
  }
}

bool EventFeedAdapter::PollSource(ISurveillanceEventSource& source,
                                  SurveillanceEvent& out) {
  if (!source.TryNext(out)) {
    return false;
  }
  ProcessEvent(out);
  return true;
}

bool EventFeedAdapter::HasActiveOrder(
    trading::OrderId order_id) const noexcept {
  return active_order_index_.contains(order_id);
}

void EventFeedAdapter::TrackActiveOrder(trading::OrderId order_id) {
  if (config_.max_active_orders == 0) {
    return;
  }
  auto [it, inserted] = active_order_index_.try_emplace(
      order_id, active_order_fifo_.end());
  if (!inserted) {
    return;
  }
  try {
    while (active_order_index_.size() > config_.max_active_orders &&
           !active_order_fifo_.empty()) {
      const trading::OrderId oldest = active_order_fifo_.front();
      active_order_fifo_.pop_front();
      active_order_index_.erase(oldest);
    }
    active_order_fifo_.push_back(order_id);
  } catch (...) {
    active_order_index_.erase(it);
    throw;
  }
  it->second = std::prev(active_order_fifo_.end());
}

void EventFeedAdapter::RemoveActiveOrder(trading::OrderId order_id) {
  const auto it = active_order_index_.find(order_id);
  if (it == active_order_index_.end()) {
    return;
  }
  active_order_fifo_.erase(it->second);
  active_order_index_.erase(it);
}

void EventFeedAdapter::ClearActiveOrders() {
  active_order_fifo_.clear();
  active_order_index_.clear();
}

}  // namespace surveillance
