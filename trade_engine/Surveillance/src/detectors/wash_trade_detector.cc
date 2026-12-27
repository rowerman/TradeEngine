#include "surveillance/detectors/wash_trade_detector.h"

#include <algorithm>
#include <cstdio>

namespace surveillance {

WashTradeDetector::WashTradeDetector(WashTradeConfig config,
                                     ISurveillanceSink* sink)
    : config_(config),
      sink_(sink),
      pairs_(config.max_account_pairs),
      symbols_(config.max_symbols) {}

void WashTradeDetector::OnEvent(const SurveillanceEvent& event) {
  switch (event.event_kind) {
    case SurveillanceEventKind::kTrade:
      HandleTrade(event);
      break;
    case SurveillanceEventKind::kGap:
      ClearTaintedState();
      break;
    case SurveillanceEventKind::kOrderNew:
    case SurveillanceEventKind::kOrderCancel:
    case SurveillanceEventKind::kOrderReject:
    case SurveillanceEventKind::kBookTop:
    case SurveillanceEventKind::kReferencePrice:
    case SurveillanceEventKind::kSessionPhaseChange:
      break;
  }
}

void WashTradeDetector::SetAccountGroup(trading::AccountId account_id,
                                        GroupId group_id) {
  if (account_id == 0) {
    return;
  }
  if (group_id == 0) {
    account_groups_.erase(account_id);
    return;
  }
  account_groups_[account_id] = group_id;
}

void WashTradeDetector::ClearAccountGroups() { account_groups_.clear(); }

bool WashTradeDetector::AreRelatedAccounts(trading::AccountId a,
                                           trading::AccountId b) const noexcept {
  if (a == 0 || b == 0) {
    return false;
  }
  if (a == b) {
    return true;
  }
  const auto it_a = account_groups_.find(a);
  if (it_a == account_groups_.end() || it_a->second == 0) {
    return false;
  }
  const auto it_b = account_groups_.find(b);
  if (it_b == account_groups_.end() || it_b->second == 0) {
    return false;
  }
  return it_a->second == it_b->second;
}

void WashTradeDetector::Reset() {
  ClearTaintedState();
  ClearAccountGroups();
  alert_count_ = 0;
  next_alert_id_ = 0;
}

void WashTradeDetector::ClearTaintedState() {
  pairs_.Clear();
  symbols_.Clear();
}

std::size_t WashTradeDetector::pair_count() const noexcept {
  return pairs_.size();
}

std::size_t WashTradeDetector::symbol_count() const noexcept {
  return symbols_.size();
}

std::uint64_t WashTradeDetector::alert_count() const noexcept {
  return alert_count_;
}

WashTradeDetector::PairState& WashTradeDetector::GetOrCreatePairState(
    const PairSymbolKey& key) {
  return pairs_.GetOrCreateWithReset(
      key,
      [this] {
        return PairState(config_.window_ns, config_.max_events_per_window);
      },
      [this](PairState& state) noexcept {
        state.Reset(config_.window_ns, config_.max_events_per_window);
      });
}

WashTradeDetector::SymbolVolumeState&
WashTradeDetector::GetOrCreateSymbolState(trading::SymbolId symbol_id) {
  return symbols_.GetOrCreateWithReset(
      symbol_id,
      [this] {
        return SymbolVolumeState(config_.window_ns,
                                 config_.max_symbol_events_per_window);
      },
      [this](SymbolVolumeState& state) noexcept {
        state.Reset(config_.window_ns, config_.max_symbol_events_per_window);
      });
}

void WashTradeDetector::RecordSymbolVolume(const SurveillanceEvent& event) {
  SymbolVolumeState& state = GetOrCreateSymbolState(event.symbol_id);
  state.trades.Push(event.event_ts_ns, static_cast<std::uint64_t>(event.qty));
}

std::uint64_t WashTradeDetector::SymbolVolume(
    trading::SymbolId symbol_id) const {
  const SymbolVolumeState* state = symbols_.Find(symbol_id);
  return state == nullptr ? 0 : state->trades.Sum();
}

void WashTradeDetector::InsertEvidence(std::deque<TradeEvidence>& evidence,
                                       std::uint64_t ts_ns,
                                       trading::SeqNum seq_no) {
  auto pos = evidence.end();
  while (pos != evidence.begin()) {
    auto prev = pos;
    --prev;
    if (prev->ts_ns <= ts_ns) {
      break;
    }
    pos = prev;
  }
  evidence.insert(pos, TradeEvidence{ts_ns, seq_no});
}

void WashTradeDetector::TrimEvidence(std::deque<TradeEvidence>& evidence,
                                     const EventTimeWindow& window) {
  const std::uint64_t watermark = window.latest_ts_ns();
  const std::uint64_t window_ns = window.window_ns();
  while (!evidence.empty() && watermark >= evidence.front().ts_ns &&
         watermark - evidence.front().ts_ns > window_ns) {
    evidence.pop_front();
  }
  while (evidence.size() > window.Count()) {
    evidence.pop_front();
  }
}

bool WashTradeDetector::RecordTrade(EventTimeWindow& window,
                                    std::deque<TradeEvidence>& evidence,
                                    std::uint64_t ts_ns, std::uint64_t qty,
                                    trading::SeqNum seq_no,
                                    std::size_t max_events) {
  const std::uint64_t next_watermark =
      std::max(window.latest_ts_ns(), ts_ns);
  if (next_watermark - ts_ns > window.window_ns()) {
    return false;
  }
  window.EvictExpired(next_watermark);
  if (max_events > 0 && window.Count() >= max_events) {
    const auto oldest = window.OldestTs();
    if (oldest.has_value() && ts_ns < *oldest) {
      return false;
    }
  }
  window.Push(ts_ns, qty);
  InsertEvidence(evidence, ts_ns, seq_no);
  TrimEvidence(evidence, window);
  return true;
}

void WashTradeDetector::AccumulateSeqRange(
    const std::deque<TradeEvidence>& evidence, std::uint64_t* start_out,
    std::uint64_t* end_out) {
  for (const auto& item : evidence) {
    if (item.seq_no < *start_out) {
      *start_out = item.seq_no;
    }
    if (item.seq_no > *end_out) {
      *end_out = item.seq_no;
    }
  }
}

std::uint64_t WashTradeDetector::SaturatingAdd(std::uint64_t a,
                                               std::uint64_t b) noexcept {
  constexpr std::uint64_t kMax = ~std::uint64_t{0};
  if (a > kMax - b) {
    return kMax;
  }
  return a + b;
}

void WashTradeDetector::HandleTrade(const SurveillanceEvent& event) {
  if (event.qty <= 0 || event.account_id == 0) {
    return;
  }
  RecordSymbolVolume(event);
  if (event.counterparty_id == 0) {
    return;
  }
  if (event.account_id == event.counterparty_id) {
    HandleSelfTrade(event);
  } else {
    HandlePairTrade(event);
  }
}

void WashTradeDetector::HandleSelfTrade(const SurveillanceEvent& event) {
  if (config_.max_account_pairs == 0) {
    return;
  }
  const AccountPairKey self_pair{event.account_id, event.account_id};
  const PairSymbolKey key{self_pair, event.symbol_id};
  PairState& state = GetOrCreatePairState(key);

  state.self.EvictExpired(event.event_ts_ns);
  TrimEvidence(state.self_evidence, state.self);
  if (!RecordTrade(state.self, state.self_evidence, event.event_ts_ns,
                   static_cast<std::uint64_t>(event.qty), event.seq_no,
                   config_.max_events_per_window)) {
    return;
  }

  const std::uint64_t self_count = state.self.Count();
  if (self_count == 0 || self_count < config_.min_self_trades) {
    return;
  }
  EmitSelfAlert(event, state, self_count);
}

void WashTradeDetector::HandlePairTrade(const SurveillanceEvent& event) {
  if (config_.max_account_pairs == 0) {
    return;
  }
  const auto canonical =
      CanonicalAccountPair(event.account_id, event.counterparty_id);
  const trading::AccountId lo = canonical.first;
  const trading::AccountId hi = canonical.second;

  const PairSymbolKey key{AccountPairKey{lo, hi}, event.symbol_id};
  PairState& state = GetOrCreatePairState(key);

  const std::uint64_t ts = event.event_ts_ns;
  // Advance both directional watermarks and evict expired entries so stale
  // quantity from the opposite direction never lingers in the sums.
  state.a_to_b.EvictExpired(ts);
  state.b_to_a.EvictExpired(ts);
  TrimEvidence(state.a_to_b_evidence, state.a_to_b);
  TrimEvidence(state.b_to_a_evidence, state.b_to_a);

  const std::uint64_t qty = static_cast<std::uint64_t>(event.qty);
  bool retained = false;
  if (event.account_id == lo) {
    retained = RecordTrade(state.a_to_b, state.a_to_b_evidence, ts, qty,
                           event.seq_no, config_.max_events_per_window);
  } else {
    retained = RecordTrade(state.b_to_a, state.b_to_a_evidence, ts, qty,
                           event.seq_no, config_.max_events_per_window);
  }
  if (!retained) {
    return;
  }

  const std::uint64_t a_to_b_qty = state.a_to_b.Sum();
  const std::uint64_t b_to_a_qty = state.b_to_a.Sum();
  const std::uint64_t total_qty = SaturatingAdd(a_to_b_qty, b_to_a_qty);
  const std::uint64_t total_trades =
      static_cast<std::uint64_t>(state.a_to_b.Count()) +
      static_cast<std::uint64_t>(state.b_to_a.Count());
  if (total_qty == 0 || total_trades == 0) {
    return;
  }
  if (total_trades < config_.min_mutual_trades) {
    return;
  }
  if (config_.min_mutual_qty > 0 &&
      total_qty < static_cast<std::uint64_t>(config_.min_mutual_qty)) {
    return;
  }
  if (!(config_.min_bidirectionality_ratio >= 0.0)) {
    return;
  }
  const std::uint64_t min_direction_qty =
      a_to_b_qty < b_to_a_qty ? a_to_b_qty : b_to_a_qty;
  const double denom =
      static_cast<double>(a_to_b_qty) + static_cast<double>(b_to_a_qty);
  const double bidir_ratio =
      denom > 0.0 ? static_cast<double>(min_direction_qty) / denom : 0.0;
  if (!(bidir_ratio >= config_.min_bidirectionality_ratio)) {
    return;
  }
  if (!(config_.min_volume_share <= 0.0)) {
    const std::uint64_t symbol_volume = SymbolVolume(event.symbol_id);
    const double share =
        symbol_volume == 0
            ? 0.0
            : static_cast<double>(total_qty) /
                  static_cast<double>(symbol_volume);
    if (!(share >= config_.min_volume_share)) {
      return;
    }
  }
  const bool related = AreRelatedAccounts(lo, hi);
  if (config_.require_related_group_for_pair && !related) {
    return;
  }
  EmitPairAlert(event, lo, hi, state, total_qty, total_trades, bidir_ratio,
                related);
}

void WashTradeDetector::EmitSelfAlert(const SurveillanceEvent& event,
                                      const PairState& state,
                                      std::uint64_t self_count) {
  AlertEvent alert{};
  alert.alert_id = next_alert_id_++;
  alert.ts_ns = event.event_ts_ns;
  alert.rule = RuleKind::kWashTrade;
  alert.severity = Severity::kHigh;
  alert.account_id = event.account_id;
  alert.counterparty_id = event.account_id;
  alert.symbol_id = event.symbol_id;

  std::uint64_t start_seq = event.seq_no;
  std::uint64_t end_seq = event.seq_no;
  AccumulateSeqRange(state.self_evidence, &start_seq, &end_seq);
  alert.evidence_seq_start = start_seq;
  alert.evidence_seq_end = end_seq;
  alert.suppressed_count = 0;
  alert.reserved = 0;
  alert.score = static_cast<double>(state.self.Sum());

  char summary[128];
  std::snprintf(summary, sizeof(summary), "self-trade count=%llu qty=%lld",
                static_cast<unsigned long long>(self_count),
                static_cast<long long>(event.qty));
  CopySummary(alert, summary);

  ++alert_count_;
  if (sink_ != nullptr) {
    sink_->OnAlert(alert);
  }
}

void WashTradeDetector::EmitPairAlert(
    const SurveillanceEvent& event, trading::AccountId lo,
    trading::AccountId hi, const PairState& state, std::uint64_t total_qty,
    std::uint64_t total_trades, double bidir_ratio, bool related) {
  AlertEvent alert{};
  alert.alert_id = next_alert_id_++;
  alert.ts_ns = event.event_ts_ns;
  alert.rule = RuleKind::kWashTrade;
  alert.severity = related ? Severity::kCritical : Severity::kHigh;
  alert.account_id = lo;
  alert.counterparty_id = hi;
  alert.symbol_id = event.symbol_id;

  std::uint64_t start_seq = event.seq_no;
  std::uint64_t end_seq = event.seq_no;
  AccumulateSeqRange(state.a_to_b_evidence, &start_seq, &end_seq);
  AccumulateSeqRange(state.b_to_a_evidence, &start_seq, &end_seq);
  alert.evidence_seq_start = start_seq;
  alert.evidence_seq_end = end_seq;
  alert.suppressed_count = 0;
  alert.reserved = 0;

  const double min_qty =
      config_.min_mutual_qty > 0 ? static_cast<double>(config_.min_mutual_qty)
                                 : 1.0;
  const double min_trades =
      config_.min_mutual_trades > 0
          ? static_cast<double>(config_.min_mutual_trades)
          : 1.0;
  const double qty_factor = static_cast<double>(total_qty) / min_qty;
  double trade_factor = static_cast<double>(total_trades) / min_trades;
  if (trade_factor < 1.0) {
    trade_factor = 1.0;
  }
  double score = qty_factor * trade_factor * (0.5 + bidir_ratio);
  if (related) {
    score *= 1.5;
  }
  alert.score = score;

  char summary[128];
  std::snprintf(summary, sizeof(summary),
                "wash trade trades=%llu qty=%llu bidir=%.3f related=%s",
                static_cast<unsigned long long>(total_trades),
                static_cast<unsigned long long>(total_qty), bidir_ratio,
                related ? "yes" : "no");
  CopySummary(alert, summary);

  ++alert_count_;
  if (sink_ != nullptr) {
    sink_->OnAlert(alert);
  }
}

}  // namespace surveillance
