#include "surveillance/detectors/layering_detector.h"

#include <cstdio>
#include <limits>

namespace surveillance {

LayeringDetector::LayeringDetector(LayeringConfig config,
                                   ISurveillanceSink* sink)
    : config_(config),
      sink_(sink),
      orders_(config.max_tracked_orders),
      accounts_(config.max_tracked_accounts),
      symbols_(config.max_tracked_symbols) {}

void LayeringDetector::OnEvent(const SurveillanceEvent& event) {
  switch (event.event_kind) {
    case SurveillanceEventKind::kBookTop:
      HandleBookTop(event);
      break;
    case SurveillanceEventKind::kOrderNew:
      HandleOrderNew(event);
      break;
    case SurveillanceEventKind::kTrade:
      HandleTrade(event);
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
    case SurveillanceEventKind::kReferencePrice:
    case SurveillanceEventKind::kSessionPhaseChange:
      break;
  }
}

void LayeringDetector::Reset() {
  ClearTaintedState();
  alert_count_ = 0;
  next_alert_id_ = 0;
}

void LayeringDetector::ClearTaintedState() {
  orders_.Clear();
  symbols_.Clear();
  accounts_.Clear();
}

std::size_t LayeringDetector::tracked_order_count() const noexcept {
  return orders_.size();
}

std::size_t LayeringDetector::tracked_account_count() const noexcept {
  return accounts_.size();
}

std::size_t LayeringDetector::tracked_symbol_count() const noexcept {
  return symbols_.size();
}

std::uint64_t LayeringDetector::alert_count() const noexcept {
  return alert_count_;
}

LayeringDetector::AccountState& LayeringDetector::GetOrCreateAccountState(
    const AccountSymbolSideKey& key) {
  return accounts_.GetOrCreateWithReset(
      key, [] { return AccountState{}; },
      [](AccountState& state) noexcept { state.Reset(); });
}

std::uint64_t LayeringDetector::SaturatingAdd(std::uint64_t a,
                                              std::uint64_t b) noexcept {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  return b > kMax - a ? kMax : a + b;
}

void LayeringDetector::HandleBookTop(const SurveillanceEvent& event) {
  if (event.price <= 0 || event.qty <= 0) {
    SymbolBookState* book = symbols_.Find(event.symbol_id);
    if (book != nullptr) {
      if (event.side == trading::Side::kBuy) {
        book->has_bid = false;
      } else {
        book->has_ask = false;
      }
    }
    return;
  }
  SymbolBookState& book = symbols_.GetOrCreate(event.symbol_id);
  if (event.side == trading::Side::kBuy) {
    book.best_bid = event.price;
    book.has_bid = true;
  } else {
    book.best_ask = event.price;
    book.has_ask = true;
  }
}

void LayeringDetector::HandleOrderNew(const SurveillanceEvent& event) {
  if (event.order_type != trading::OrderType::kLimit) {
    return;
  }
  if (event.account_id == 0 || event.price <= 0 || event.qty <= 0 ||
      event.qty < config_.min_layer_order_qty) {
    return;
  }

  TrackedOrder tracked;
  tracked.submit_ts_ns = event.event_ts_ns;
  tracked.account_id = event.account_id;
  tracked.symbol_id = event.symbol_id;
  tracked.side = event.side;
  tracked.price = event.price;
  tracked.qty = event.qty;
  tracked.seq_no = event.seq_no;

  const SymbolBookState* book = symbols_.Find(event.symbol_id);
  if (book != nullptr) {
    if (book->has_bid) {
      tracked.snapshot_best_bid = book->best_bid;
      tracked.has_snapshot_bid = true;
    }
    if (book->has_ask) {
      tracked.snapshot_best_ask = book->best_ask;
      tracked.has_snapshot_ask = true;
    }
  }

  orders_.Insert(event.order_id, tracked);
}

void LayeringDetector::HandleTrade(const SurveillanceEvent& event) {
  if (event.qty <= 0) {
    return;
  }
  const trading::Side opposite = event.side == trading::Side::kBuy
                                     ? trading::Side::kSell
                                     : trading::Side::kBuy;
  RecordFill(event.account_id, event.symbol_id, event.side, event.event_ts_ns);
  RecordFill(event.counterparty_id, event.symbol_id, opposite,
             event.event_ts_ns);
}

void LayeringDetector::RecordFill(trading::AccountId account_id,
                                  trading::SymbolId symbol_id,
                                  trading::Side side, std::uint64_t ts_ns) {
  if (account_id == 0) {
    return;
  }
  const AccountSymbolSideKey key{account_id, symbol_id, side};
  AccountState& state = GetOrCreateAccountState(key);

  auto pos = state.fill_ts_ns.begin();
  while (pos != state.fill_ts_ns.end() && *pos <= ts_ns) {
    ++pos;
  }
  state.fill_ts_ns.insert(pos, ts_ns);
  if (ts_ns > state.fill_watermark_ts_ns) {
    state.fill_watermark_ts_ns = ts_ns;
  }
  while (!state.fill_ts_ns.empty() &&
         state.fill_watermark_ts_ns >= state.fill_ts_ns.front() &&
         state.fill_watermark_ts_ns - state.fill_ts_ns.front() >
             config_.opposite_fill_window_ns) {
    state.fill_ts_ns.pop_front();
  }
  while (state.fill_ts_ns.size() > kMaxFillEventsPerState) {
    state.fill_ts_ns.pop_front();
  }
}

bool LayeringDetector::HasRecentOppositeFill(
    trading::AccountId account_id, trading::SymbolId symbol_id,
    trading::Side layering_side, std::uint64_t earliest_submit_ts_ns,
    std::uint64_t cancel_ts_ns) const {
  const trading::Side fill_side = layering_side == trading::Side::kBuy
                                      ? trading::Side::kSell
                                      : trading::Side::kBuy;
  const AccountSymbolSideKey key{account_id, symbol_id, fill_side};
  const AccountState* state = accounts_.Find(key);
  if (state == nullptr) {
    return false;
  }
  for (const std::uint64_t ts_ns : state->fill_ts_ns) {
    if (ts_ns >= earliest_submit_ts_ns && ts_ns <= cancel_ts_ns &&
        cancel_ts_ns - ts_ns <= config_.opposite_fill_window_ns) {
      return true;
    }
  }
  return false;
}

bool LayeringDetector::HasFavorableTopMove(
    trading::SymbolId symbol_id, trading::Side layering_side,
    const CancelLeg* snapshot_ref) const {
  if (snapshot_ref == nullptr) {
    return false;
  }
  const SymbolBookState* book = symbols_.Find(symbol_id);
  if (book == nullptr) {
    return false;
  }
  if (layering_side == trading::Side::kBuy) {
    return snapshot_ref->has_snapshot_bid && book->has_bid &&
           book->best_bid > snapshot_ref->snapshot_best_bid;
  }
  return snapshot_ref->has_snapshot_ask && book->has_ask &&
         book->best_ask < snapshot_ref->snapshot_best_ask;
}

void LayeringDetector::InsertCancelLegBounded(std::deque<CancelLeg>& legs,
                                              const CancelLeg& leg,
                                              std::size_t max_cancels) {
  if (max_cancels == 0) {
    return;
  }
  auto pos = legs.end();
  while (pos != legs.begin()) {
    auto prev = pos;
    --prev;
    if (prev->cancel_ts_ns <= leg.cancel_ts_ns) {
      break;
    }
    pos = prev;
  }
  legs.insert(pos, leg);
  while (legs.size() > max_cancels) {
    legs.pop_front();
  }
}

void LayeringDetector::HandleOrderCancel(const SurveillanceEvent& event) {
  TrackedOrder* tracked = orders_.Find(event.order_id);
  if (tracked == nullptr) {
    return;
  }
  if (tracked->account_id != event.account_id ||
      tracked->symbol_id != event.symbol_id) {
    return;
  }
  const TrackedOrder order = *tracked;
  orders_.Erase(event.order_id);

  const AccountSymbolSideKey key{order.account_id, order.symbol_id, order.side};
  AccountState& state = GetOrCreateAccountState(key);

  if (event.event_ts_ns > state.cancel_watermark_ts_ns) {
    state.cancel_watermark_ts_ns = event.event_ts_ns;
  }
  const std::uint64_t watermark = state.cancel_watermark_ts_ns;
  if (watermark >= event.event_ts_ns &&
      watermark - event.event_ts_ns > config_.cancel_burst_window_ns) {
    return;
  }

  while (!state.recent_cancels.empty() &&
         watermark >= state.recent_cancels.front().cancel_ts_ns &&
         watermark - state.recent_cancels.front().cancel_ts_ns >
             config_.cancel_burst_window_ns) {
    state.recent_cancels.pop_front();
  }

  CancelLeg leg;
  leg.price = order.price;
  leg.qty = order.qty;
  leg.submit_ts_ns = order.submit_ts_ns;
  leg.cancel_ts_ns = event.event_ts_ns;
  leg.submit_seq_no = order.seq_no;
  leg.cancel_seq_no = event.seq_no;
  leg.snapshot_best_bid = order.snapshot_best_bid;
  leg.snapshot_best_ask = order.snapshot_best_ask;
  leg.has_snapshot_bid = order.has_snapshot_bid;
  leg.has_snapshot_ask = order.has_snapshot_ask;
  InsertCancelLegBounded(state.recent_cancels, leg,
                         config_.max_recent_cancels_per_key);

  auto qualifies = [&](const CancelLeg& candidate) -> bool {
    if (candidate.cancel_ts_ns > watermark ||
        candidate.submit_ts_ns > watermark) {
      return false;
    }
    if (watermark - candidate.cancel_ts_ns > config_.cancel_burst_window_ns) {
      return false;
    }
    return watermark - candidate.submit_ts_ns <= config_.stack_window_ns;
  };

  std::size_t distinct_levels = 0;
  std::uint64_t total_qty = 0;
  std::uint64_t evidence_start = 0;
  std::uint64_t evidence_end = 0;
  std::uint64_t earliest_submit_ts_ns = 0;
  bool has_qualifying = false;
  bool has_evidence = false;
  const CancelLeg* snapshot_ref = nullptr;

  for (std::size_t i = 0; i < state.recent_cancels.size(); ++i) {
    const CancelLeg& candidate = state.recent_cancels[i];
    if (!qualifies(candidate)) {
      continue;
    }
    bool seen_price = false;
    for (std::size_t j = 0; j < i; ++j) {
      const CancelLeg& earlier = state.recent_cancels[j];
      if (qualifies(earlier) && earlier.price == candidate.price) {
        seen_price = true;
        break;
      }
    }
    if (!seen_price) {
      ++distinct_levels;
    }
    total_qty = SaturatingAdd(
        total_qty, static_cast<std::uint64_t>(candidate.qty));
    if (!has_qualifying ||
        candidate.submit_ts_ns < earliest_submit_ts_ns) {
      earliest_submit_ts_ns = candidate.submit_ts_ns;
      has_qualifying = true;
    }
    if (!has_evidence) {
      evidence_start = candidate.submit_seq_no;
      evidence_end = candidate.cancel_seq_no;
      has_evidence = true;
    } else {
      if (candidate.submit_seq_no < evidence_start) {
        evidence_start = candidate.submit_seq_no;
      }
      if (candidate.cancel_seq_no > evidence_end) {
        evidence_end = candidate.cancel_seq_no;
      }
    }
    const bool has_side_snapshot = order.side == trading::Side::kBuy
                                       ? candidate.has_snapshot_bid
                                       : candidate.has_snapshot_ask;
    if (has_side_snapshot) {
      if (snapshot_ref == nullptr ||
          candidate.submit_ts_ns < snapshot_ref->submit_ts_ns) {
        snapshot_ref = &candidate;
      }
    }
  }

  const std::uint64_t min_levels = config_.min_price_levels;
  const std::uint64_t min_total =
      config_.min_total_layer_qty > 0
          ? static_cast<std::uint64_t>(config_.min_total_layer_qty)
          : 0;
  if (distinct_levels < min_levels || total_qty < min_total) {
    return;
  }
  if (!has_qualifying) {
    earliest_submit_ts_ns = event.event_ts_ns;
  }
  if (config_.require_opposite_fill_or_move &&
      !HasRecentOppositeFill(order.account_id, order.symbol_id, order.side,
                             earliest_submit_ts_ns, event.event_ts_ns) &&
      !HasFavorableTopMove(order.symbol_id, order.side, snapshot_ref)) {
    return;
  }

  if (evidence_end < evidence_start) {
    evidence_end = evidence_start;
  }
  EmitAlert(order.account_id, order.symbol_id, order.side, event.event_ts_ns,
            distinct_levels, total_qty, evidence_start, evidence_end);
  state.recent_cancels.clear();
}

void LayeringDetector::HandleOrderReject(const SurveillanceEvent& event) {
  TrackedOrder* tracked = orders_.Find(event.order_id);
  if (tracked == nullptr) {
    return;
  }
  if (tracked->account_id != event.account_id ||
      tracked->symbol_id != event.symbol_id ||
      tracked->side != event.side) {
    return;
  }
  orders_.Erase(event.order_id);
}

void LayeringDetector::EmitAlert(trading::AccountId account_id,
                                 trading::SymbolId symbol_id,
                                 trading::Side side,
                                 std::uint64_t cancel_ts_ns,
                                 std::size_t distinct_levels,
                                 std::uint64_t total_qty,
                                 std::uint64_t evidence_seq_start,
                                 std::uint64_t evidence_seq_end) {
  AlertEvent alert{};
  alert.alert_id = next_alert_id_++;
  alert.ts_ns = cancel_ts_ns;
  alert.rule = RuleKind::kLayering;
  const std::uint64_t critical_levels =
      static_cast<std::uint64_t>(config_.min_price_levels) + 2;
  alert.severity = static_cast<std::uint64_t>(distinct_levels) >= critical_levels
                       ? Severity::kCritical
                       : Severity::kHigh;
  alert.account_id = account_id;
  alert.counterparty_id = 0;
  alert.symbol_id = symbol_id;
  alert.evidence_seq_start = evidence_seq_start;
  alert.evidence_seq_end = evidence_seq_end;
  alert.suppressed_count = 0;
  alert.reserved = 0;

  const double min_total =
      config_.min_total_layer_qty > 0
          ? static_cast<double>(config_.min_total_layer_qty)
          : 1.0;
  alert.score = static_cast<double>(distinct_levels) *
                (static_cast<double>(total_qty) / min_total);

  char summary[128];
  std::snprintf(summary, sizeof(summary),
                "layering levels=%llu total_qty=%llu side=%s",
                static_cast<unsigned long long>(distinct_levels),
                static_cast<unsigned long long>(total_qty),
                side == trading::Side::kBuy ? "buy" : "sell");
  CopySummary(alert, summary);

  ++alert_count_;
  if (sink_ != nullptr) {
    sink_->OnAlert(alert);
  }
}

}  // namespace surveillance
