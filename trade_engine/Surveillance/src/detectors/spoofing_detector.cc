#include "surveillance/detectors/spoofing_detector.h"

#include <cmath>
#include <cstdio>

namespace surveillance {

SpoofingDetector::SpoofingDetector(SpoofingConfig config,
                                   ISurveillanceSink* sink)
    : config_(config),
      sink_(sink),
      orders_(config.max_tracked_orders),
      symbols_(config.max_tracked_symbols),
      accounts_(config.max_tracked_accounts) {}

void SpoofingDetector::OnEvent(const SurveillanceEvent& event) {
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

void SpoofingDetector::Reset() {
  ClearTaintedState();
  alert_count_ = 0;
  next_alert_id_ = 0;
}

void SpoofingDetector::ClearTaintedState() {
  orders_.Clear();
  symbols_.Clear();
  accounts_.Clear();
  episode_count_ = 0;
}

std::size_t SpoofingDetector::tracked_order_count() const noexcept {
  return orders_.size();
}

std::size_t SpoofingDetector::tracked_symbol_count() const noexcept {
  return symbols_.size();
}

std::size_t SpoofingDetector::tracked_account_count() const noexcept {
  return accounts_.size();
}

std::uint64_t SpoofingDetector::alert_count() const noexcept {
  return alert_count_;
}

std::uint64_t SpoofingDetector::episode_count() const noexcept {
  return episode_count_;
}

SpoofingDetector::AccountSymbolState&
SpoofingDetector::GetOrCreateAccountState(const AccountSymbolKey& key) {
  return accounts_.GetOrCreateWithReset(
      key,
      [this] {
        return AccountSymbolState(config_.repeat_window_ns,
                                  config_.max_episodes_per_account_symbol);
      },
      [this](AccountSymbolState& state) noexcept {
        state.Reset(config_.repeat_window_ns,
                    config_.max_episodes_per_account_symbol);
      });
}

bool SpoofingDetector::IsLargeOrder(trading::SymbolId symbol_id,
                                    trading::Qty qty) const {
  if (qty <= 0 || qty < config_.min_large_order_qty) {
    return false;
  }
  const SymbolBookState* book = symbols_.Find(symbol_id);
  if (book != nullptr && book->has_avg_qty && book->avg_top_book_qty > 0.0 &&
      std::isfinite(config_.large_order_qty_multiplier) &&
      config_.large_order_qty_multiplier > 0.0) {
    const double threshold =
        config_.large_order_qty_multiplier * book->avg_top_book_qty;
    if (static_cast<double>(qty) < threshold) {
      return false;
    }
  }
  return true;
}

void SpoofingDetector::HandleBookTop(const SurveillanceEvent& event) {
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
  const double qty = static_cast<double>(event.qty);
  if (!book.has_avg_qty) {
    book.avg_top_book_qty = qty;
    book.has_avg_qty = true;
  } else {
    book.avg_top_book_qty =
        (1.0 - kBookQtyEwmaAlpha) * book.avg_top_book_qty +
        kBookQtyEwmaAlpha * qty;
  }
}

void SpoofingDetector::HandleOrderNew(const SurveillanceEvent& event) {
  if (event.order_type != trading::OrderType::kLimit) {
    return;
  }
  if (!IsLargeOrder(event.symbol_id, event.qty)) {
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

void SpoofingDetector::HandleTrade(const SurveillanceEvent& event) {
  if (event.qty <= 0) {
    return;
  }
  if (event.side == trading::Side::kBuy) {
    RecordFill(event.account_id, event.symbol_id, trading::Side::kBuy,
               event.event_ts_ns);
    RecordFill(event.counterparty_id, event.symbol_id, trading::Side::kSell,
               event.event_ts_ns);
  } else {
    RecordFill(event.account_id, event.symbol_id, trading::Side::kSell,
               event.event_ts_ns);
    RecordFill(event.counterparty_id, event.symbol_id, trading::Side::kBuy,
               event.event_ts_ns);
  }
}

void SpoofingDetector::RecordFill(trading::AccountId account_id,
                                  trading::SymbolId symbol_id,
                                  trading::Side side, std::uint64_t ts_ns) {
  if (account_id == 0) {
    return;
  }
  const AccountSymbolKey key{account_id, symbol_id};
  AccountSymbolState& state = GetOrCreateAccountState(key);
  if (side == trading::Side::kBuy) {
    if (!state.has_buy_fill || ts_ns >= state.last_buy_fill_ts_ns) {
      state.last_buy_fill_ts_ns = ts_ns;
      state.has_buy_fill = true;
    }
  } else {
    if (!state.has_sell_fill || ts_ns >= state.last_sell_fill_ts_ns) {
      state.last_sell_fill_ts_ns = ts_ns;
      state.has_sell_fill = true;
    }
  }
}

bool SpoofingDetector::HasRecentOppositeFill(
    const AccountSymbolState& state, trading::Side spoof_side,
    std::uint64_t submit_ts_ns, std::uint64_t cancel_ts_ns,
    std::uint64_t* fill_ts_out) const {
  bool has_fill = false;
  std::uint64_t fill_ts = 0;
  if (spoof_side == trading::Side::kBuy) {
    has_fill = state.has_sell_fill;
    fill_ts = state.last_sell_fill_ts_ns;
  } else {
    has_fill = state.has_buy_fill;
    fill_ts = state.last_buy_fill_ts_ns;
  }
  if (!has_fill || fill_ts < submit_ts_ns || fill_ts > cancel_ts_ns) {
    return false;
  }
  if (cancel_ts_ns - fill_ts > config_.cancel_after_trade_window_ns) {
    return false;
  }
  if (fill_ts_out != nullptr) {
    *fill_ts_out = fill_ts;
  }
  return true;
}

bool SpoofingDetector::HasFavorableTopMove(const TrackedOrder& order) const {
  if (!config_.require_favorable_top_move) {
    return true;
  }
  const SymbolBookState* book = symbols_.Find(order.symbol_id);
  if (book == nullptr) {
    return false;
  }
  if (order.side == trading::Side::kBuy) {
    return order.has_snapshot_bid && book->has_bid &&
           book->best_bid > order.snapshot_best_bid;
  }
  return order.has_snapshot_ask && book->has_ask &&
         book->best_ask < order.snapshot_best_ask;
}

void SpoofingDetector::HandleOrderCancel(const SurveillanceEvent& event) {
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

  const AccountSymbolKey key{order.account_id, order.symbol_id};
  const AccountSymbolState* state = accounts_.Find(key);
  if (state == nullptr) {
    return;
  }

  std::uint64_t fill_ts = 0;
  if (!HasRecentOppositeFill(*state, order.side, order.submit_ts_ns,
                             event.event_ts_ns, &fill_ts)) {
    return;
  }
  if (!HasFavorableTopMove(order)) {
    return;
  }

  AccountSymbolState& account_state = GetOrCreateAccountState(key);
  account_state.episodes.Push(event.event_ts_ns, 1);
  const std::uint64_t watermark = account_state.episodes.latest_ts_ns();
  if (watermark - event.event_ts_ns > config_.repeat_window_ns) {
    return;
  }
  ++episode_count_;
  auto pos = account_state.evidence.end();
  while (pos != account_state.evidence.begin()) {
    auto prev = pos;
    --prev;
    if (prev->ts_ns <= event.event_ts_ns) {
      break;
    }
    pos = prev;
  }
  account_state.evidence.insert(
      pos, EpisodeEvidence{event.event_ts_ns, order.seq_no});

  while (!account_state.evidence.empty() &&
         watermark >= account_state.evidence.front().ts_ns &&
         watermark - account_state.evidence.front().ts_ns >
             config_.repeat_window_ns) {
    account_state.evidence.pop_front();
  }
  while (account_state.evidence.size() > account_state.episodes.Count()) {
    account_state.evidence.pop_front();
  }

  const std::uint64_t repeat_count = account_state.episodes.Count();
  if (repeat_count >= config_.min_repeat_count) {
    double avg_top_book_qty = 0.0;
    const SymbolBookState* book = symbols_.Find(order.symbol_id);
    if (book != nullptr && book->has_avg_qty) {
      avg_top_book_qty = book->avg_top_book_qty;
    }
    EmitAlert(order, event.event_ts_ns, event.seq_no, repeat_count,
              avg_top_book_qty, event.event_ts_ns - fill_ts);
  }
}

void SpoofingDetector::HandleOrderReject(const SurveillanceEvent& event) {
  orders_.Erase(event.order_id);
}

void SpoofingDetector::EmitAlert(const TrackedOrder& order,
                                 std::uint64_t cancel_ts_ns,
                                 trading::SeqNum cancel_seq_no,
                                 std::uint64_t repeat_count,
                                 double avg_top_book_qty,
                                 std::uint64_t cancel_after_fill_ns) {
  AlertEvent alert{};
  alert.alert_id = next_alert_id_++;
  alert.ts_ns = cancel_ts_ns;
  alert.rule = RuleKind::kSpoofing;
  const std::uint64_t repeat_threshold = config_.min_repeat_count;
  alert.severity = (repeat_threshold > 0 &&
                    repeat_count >= repeat_threshold * 2)
                       ? Severity::kCritical
                       : Severity::kHigh;
  alert.account_id = order.account_id;
  alert.counterparty_id = 0;
  alert.symbol_id = order.symbol_id;

  const AccountSymbolKey key{order.account_id, order.symbol_id};
  const AccountSymbolState* state = accounts_.Find(key);
  std::uint64_t evidence_start = order.seq_no;
  if (state != nullptr && !state->evidence.empty()) {
    evidence_start = state->evidence.front().start_seq;
    for (const auto& entry : state->evidence) {
      if (entry.start_seq < evidence_start) {
        evidence_start = entry.start_seq;
      }
    }
  }
  alert.evidence_seq_start = evidence_start;
  alert.evidence_seq_end =
      cancel_seq_no >= evidence_start ? cancel_seq_no : evidence_start;
  alert.suppressed_count = 0;
  alert.reserved = 0;

  const double threshold_qty =
      avg_top_book_qty > 0.0
          ? config_.large_order_qty_multiplier * avg_top_book_qty
          : static_cast<double>(config_.min_large_order_qty);
  double qty_multiple = 1.0;
  if (threshold_qty > 0.0) {
    qty_multiple = static_cast<double>(order.qty) / threshold_qty;
  }
  alert.score = static_cast<double>(repeat_count) *
                (qty_multiple > 1.0 ? qty_multiple : 1.0);

  char summary[128];
  std::snprintf(summary, sizeof(summary),
                "spoofing repeats=%llu side=%s qty=%lld "
                "cancel_after_fill_ns=%llu",
                static_cast<unsigned long long>(repeat_count),
                order.side == trading::Side::kBuy ? "buy" : "sell",
                static_cast<long long>(order.qty),
                static_cast<unsigned long long>(cancel_after_fill_ns));
  CopySummary(alert, summary);

  ++alert_count_;
  if (sink_ != nullptr) {
    sink_->OnAlert(alert);
  }
}

}  // namespace surveillance
