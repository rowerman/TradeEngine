#include "surveillance/detectors/cancel_ratio_detector.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace surveillance {

CancelRatioDetector::CancelRatioDetector(CancelRatioConfig config,
                                         ISurveillanceSink* sink)
    : config_(config),
      sink_(sink),
      accounts_(config_.max_accounts),
      orders_(config_.max_orders) {
  if (!std::isfinite(config_.max_cancel_ratio) ||
      config_.max_cancel_ratio < 0.0) {
    config_.max_cancel_ratio = 0.85;
  }
  if (!std::isfinite(config_.min_flash_cancel_ratio) ||
      config_.min_flash_cancel_ratio < 0.0) {
    config_.min_flash_cancel_ratio = 0.5;
  }
  if (config_.max_events_per_window == 0) {
    config_.max_events_per_window = 256;
  }
}

void CancelRatioDetector::OnEvent(const SurveillanceEvent& event) {
  switch (event.event_kind) {
    case SurveillanceEventKind::kOrderNew:
      HandleOrderNew(event);
      break;
    case SurveillanceEventKind::kOrderCancel:
      HandleOrderCancel(event);
      break;
    case SurveillanceEventKind::kOrderReject:
      HandleOrderReject(event);
      break;
    case SurveillanceEventKind::kGap:
      ClearTaintedState();
      break;
    case SurveillanceEventKind::kTrade:
    case SurveillanceEventKind::kBookTop:
    case SurveillanceEventKind::kReferencePrice:
    case SurveillanceEventKind::kSessionPhaseChange:
      break;
  }
}

void CancelRatioDetector::Reset() {
  ClearTaintedState();
  alert_count_ = 0;
  next_alert_id_ = 0;
}

void CancelRatioDetector::ClearTaintedState() {
  accounts_.Clear();
  orders_.Clear();
}

std::size_t CancelRatioDetector::tracked_account_count() const noexcept {
  return accounts_.size();
}

std::size_t CancelRatioDetector::tracked_order_count() const noexcept {
  return orders_.size();
}

std::uint64_t CancelRatioDetector::alert_count() const noexcept {
  return alert_count_;
}

CancelRatioDetector::AccountState&
CancelRatioDetector::GetOrCreateAccountState(const AccountSymbolKey& key) {
  return accounts_.GetOrCreateWithReset(
      key,
      [this] {
        AccountState state;
        state.Reset(config_.window_ns, config_.burst_window_ns,
                    config_.max_events_per_window);
        return state;
      },
      [this](AccountState& state) noexcept {
        state.Reset(config_.window_ns, config_.burst_window_ns,
                    config_.max_events_per_window);
      });
}

void CancelRatioDetector::PruneSeqWindow(std::deque<SeqEntry>& seqs,
                                         std::uint64_t watermark_ts_ns,
                                         std::uint64_t window_ns) {
  while (!seqs.empty() &&
         watermark_ts_ns - seqs.front().ts_ns > window_ns) {
    seqs.pop_front();
  }
}

void CancelRatioDetector::MirrorSeqPush(std::deque<SeqEntry>& seqs,
                                        std::uint64_t ts_ns,
                                        trading::SeqNum seq_no,
                                        std::uint64_t watermark_ts_ns) const {
  if (watermark_ts_ns - ts_ns > config_.window_ns) {
    return;
  }
  PruneSeqWindow(seqs, watermark_ts_ns, config_.window_ns);

  if (config_.max_events_per_window != 0 &&
      seqs.size() >= config_.max_events_per_window) {
    if (!seqs.empty() && ts_ns < seqs.front().ts_ns) {
      return;
    }
    if (!seqs.empty()) {
      seqs.pop_front();
    }
  }

  const SeqEntry entry{ts_ns, seq_no};
  if (seqs.empty() || seqs.back().ts_ns <= ts_ns) {
    seqs.push_back(entry);
    return;
  }
  auto it = seqs.end();
  while (it != seqs.begin()) {
    auto prev = it;
    --prev;
    if (prev->ts_ns <= ts_ns) {
      break;
    }
    it = prev;
  }
  seqs.insert(it, entry);
}

void CancelRatioDetector::SyncWindows(AccountState& state,
                                      std::uint64_t ts_ns) {
  state.last_ts_ns = std::max(state.last_ts_ns, ts_ns);
  state.order_events.EvictExpired(state.last_ts_ns);
  state.cancel_events.EvictExpired(state.last_ts_ns);
  state.flash_cancel_events.EvictExpired(state.last_ts_ns);
  state.burst_events.EvictExpired(state.last_ts_ns);
  PruneSeqWindow(state.order_seqs, state.last_ts_ns, config_.window_ns);
  if (state.order_events.Empty()) {
    state.order_seqs.clear();
  }
  if (state.cancel_events.Empty()) {
    state.min_lifetime_ns = 0;
    state.last_lifetime_ns = 0;
    state.has_lifetime_ns = false;
  }
}

void CancelRatioDetector::PushOrderEvent(AccountState& state,
                                         const SurveillanceEvent& event) {
  state.order_events.Push(event.event_ts_ns, 1);
  MirrorSeqPush(state.order_seqs, event.event_ts_ns, event.seq_no,
                state.order_events.latest_ts_ns());
  state.burst_events.Push(event.event_ts_ns, 1);
}

void CancelRatioDetector::SeqRangeForEvidence(const AccountState& state,
                                              const SurveillanceEvent& event,
                                              std::uint64_t& start_seq,
                                              std::uint64_t& end_seq) {
  start_seq = event.seq_no;
  end_seq = event.seq_no;
  for (const SeqEntry& entry : state.order_seqs) {
    const std::uint64_t seq = static_cast<std::uint64_t>(entry.seq_no);
    start_seq = std::min(start_seq, seq);
    end_seq = std::max(end_seq, seq);
  }
  if (start_seq > end_seq) {
    std::swap(start_seq, end_seq);
  }
}

void CancelRatioDetector::HandleOrderNew(const SurveillanceEvent& event) {
  if (event.account_id == 0) {
    return;
  }

  const AccountSymbolKey key{event.account_id, event.symbol_id};
  AccountState& state = GetOrCreateAccountState(key);
  SyncWindows(state, event.event_ts_ns);

  PushOrderEvent(state, event);
  orders_.Insert(event.order_id,
                 OrderSubmitMeta{event.event_ts_ns, event.account_id,
                                 event.symbol_id, event.seq_no});

  const bool in_burst_window =
      state.last_ts_ns - event.event_ts_ns <= config_.burst_window_ns;
  if (in_burst_window && config_.min_order_burst_rate > 0 &&
      static_cast<std::uint64_t>(state.burst_events.Count()) >=
          config_.min_order_burst_rate &&
      state.order_events.Count() >=
          static_cast<std::size_t>(config_.min_samples)) {
    std::uint64_t start_seq = 0;
    std::uint64_t end_seq = 0;
    SeqRangeForEvidence(state, event, start_seq, end_seq);
    EmitBurstAlert(event, state.order_events.Count(),
                   state.burst_events.Count(), start_seq, end_seq);
  }
}

void CancelRatioDetector::HandleOrderCancel(const SurveillanceEvent& event) {
  if (event.account_id == 0) {
    return;
  }

  OrderSubmitMeta* meta = orders_.Find(event.order_id);
  if (meta != nullptr &&
      (meta->account_id != event.account_id ||
       meta->symbol_id != event.symbol_id)) {
    return;
  }

  const AccountSymbolKey key{event.account_id, event.symbol_id};
  AccountState& state = GetOrCreateAccountState(key);
  SyncWindows(state, event.event_ts_ns);

  OrderSubmitMeta copy{};
  bool has_meta = false;
  if (meta != nullptr) {
    copy = *meta;
    orders_.Erase(event.order_id);
    has_meta = true;
  }

  if (state.last_ts_ns - event.event_ts_ns > config_.window_ns) {
    return;
  }

  if (has_meta && event.event_ts_ns >= copy.submit_ts_ns) {
    const std::uint64_t lifetime_ns =
        event.event_ts_ns - copy.submit_ts_ns;
    if (!state.has_lifetime_ns || lifetime_ns < state.min_lifetime_ns) {
      state.min_lifetime_ns = lifetime_ns;
    }
    state.last_lifetime_ns = lifetime_ns;
    state.has_lifetime_ns = true;
    if (lifetime_ns < config_.flash_cancel_lifetime_ns) {
      state.flash_cancel_events.Push(event.event_ts_ns, 1);
    }
  }

  state.cancel_events.Push(event.event_ts_ns, 1);

  const std::size_t order_count = state.order_events.Count();
  if (order_count == 0 ||
      order_count < static_cast<std::size_t>(config_.min_samples)) {
    return;
  }

  const std::size_t cancel_count = state.cancel_events.Count();
  const std::size_t flash_count = state.flash_cancel_events.Count();
  const double cancel_ratio = static_cast<double>(cancel_count) /
                              static_cast<double>(order_count);
  const double flash_ratio =
      cancel_count > 0 ? static_cast<double>(flash_count) /
                             static_cast<double>(cancel_count)
                       : 0.0;

  const bool flash_trigger =
      flash_count > 0 && flash_ratio >= config_.min_flash_cancel_ratio;
  const bool ratio_trigger = cancel_ratio >= config_.max_cancel_ratio;
  if (!flash_trigger && !ratio_trigger) {
    return;
  }

  std::uint64_t start_seq = 0;
  std::uint64_t end_seq = 0;
  SeqRangeForEvidence(state, event, start_seq, end_seq);
  EmitCancelAlert(event.account_id, event.symbol_id, order_count,
                  cancel_count, flash_count, cancel_ratio, flash_ratio,
                  state.min_lifetime_ns, state.last_lifetime_ns, event,
                  start_seq, end_seq);
}

void CancelRatioDetector::HandleOrderReject(const SurveillanceEvent& event) {
  if (event.account_id == 0) {
    return;
  }
  OrderSubmitMeta* meta = orders_.Find(event.order_id);
  if (meta != nullptr && meta->account_id == event.account_id &&
      meta->symbol_id == event.symbol_id) {
    orders_.Erase(event.order_id);
  }
}

void CancelRatioDetector::EmitBurstAlert(const SurveillanceEvent& event,
                                         std::size_t order_count,
                                         std::size_t burst_count,
                                         std::uint64_t evidence_start,
                                         std::uint64_t evidence_end) {
  double rate_per_sec = static_cast<double>(burst_count);
  if (config_.burst_window_ns > 0) {
    rate_per_sec = static_cast<double>(burst_count) * 1'000'000'000.0 /
                   static_cast<double>(config_.burst_window_ns);
  }
  if (!std::isfinite(rate_per_sec)) {
    rate_per_sec = static_cast<double>(burst_count);
  }

  AlertEvent alert{};
  alert.ts_ns = event.event_ts_ns;
  alert.rule = RuleKind::kAbnormalCancelRatio;
  alert.severity = Severity::kHigh;
  alert.account_id = event.account_id;
  alert.counterparty_id = 0;
  alert.symbol_id = event.symbol_id;
  alert.evidence_seq_start = evidence_start;
  alert.evidence_seq_end = evidence_end;
  alert.suppressed_count = 0;
  alert.reserved = 0;
  alert.score = rate_per_sec;

  char summary[128];
  std::snprintf(
      summary, sizeof(summary),
      "order_burst orders=%zu burst=%zu rate_per_sec=%.1f window_ns=%llu",
      order_count, burst_count, rate_per_sec,
      static_cast<unsigned long long>(config_.burst_window_ns));
  CopySummary(alert, summary);

  PublishAlert(alert);
}

void CancelRatioDetector::EmitCancelAlert(
    trading::AccountId account_id, trading::SymbolId symbol_id,
    std::size_t order_count, std::size_t cancel_count,
    std::size_t flash_count, double cancel_ratio, double flash_ratio,
    std::uint64_t min_lifetime_ns, std::uint64_t last_lifetime_ns,
    const SurveillanceEvent& event, std::uint64_t evidence_start,
    std::uint64_t evidence_end) {
  const bool flash_trigger =
      flash_count > 0 && flash_ratio >= config_.min_flash_cancel_ratio;

  AlertEvent alert{};
  alert.ts_ns = event.event_ts_ns;
  alert.rule = RuleKind::kAbnormalCancelRatio;
  alert.severity = flash_trigger ? Severity::kCritical : Severity::kHigh;
  alert.account_id = account_id;
  alert.counterparty_id = 0;
  alert.symbol_id = symbol_id;
  alert.evidence_seq_start = evidence_start;
  alert.evidence_seq_end = evidence_end;
  alert.suppressed_count = 0;
  alert.reserved = 0;
  alert.score = std::max(cancel_ratio, flash_ratio);

  char summary[128];
  std::snprintf(
      summary, sizeof(summary),
      "cancel_ratio=%.3f cancels=%zu orders=%zu flash=%zu flash_ratio=%.3f "
      "min_life_ns=%llu last_life_ns=%llu",
      cancel_ratio, cancel_count, order_count, flash_count, flash_ratio,
      static_cast<unsigned long long>(min_lifetime_ns),
      static_cast<unsigned long long>(last_lifetime_ns));
  CopySummary(alert, summary);

  PublishAlert(alert);
}

void CancelRatioDetector::PublishAlert(AlertEvent& alert) {
  alert.alert_id = next_alert_id_++;
  ++alert_count_;
  if (sink_ != nullptr) {
    sink_->OnAlert(alert);
  }
}

}  // namespace surveillance
