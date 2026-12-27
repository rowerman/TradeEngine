#include "surveillance/detectors/auction_detector.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <vector>

namespace surveillance {

namespace {

std::uint64_t SatAdd(std::uint64_t a, std::uint64_t b) {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  return b > kMax - a ? kMax : a + b;
}

}  // namespace

AuctionDetector::AuctionDetector(AuctionConfig config, ISurveillanceSink* sink)
    : config_(config),
      sink_(sink),
      symbols_(config_.max_symbols),
      orders_(config_.max_orders) {
  if (!std::isfinite(config_.min_ref_price_drop_bps) ||
      config_.min_ref_price_drop_bps < 0.0) {
    config_.min_ref_price_drop_bps = 150.0;
  }
  if (config_.min_inducing_order_qty < 0) {
    config_.min_inducing_order_qty = 1000;
  }
  if (!std::isfinite(config_.limit_price_band_bps) ||
      config_.limit_price_band_bps < 0.0) {
    config_.limit_price_band_bps = 950.0;
  }
}

bool AuctionDetector::IsAuctionPhase(trading::SessionPhase phase) noexcept {
  return phase == trading::SessionPhase::kOpeningAuction ||
         phase == trading::SessionPhase::kClosingAuction;
}

void AuctionDetector::OnEvent(const SurveillanceEvent& event) {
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
    case SurveillanceEventKind::kReferencePrice:
      HandleReferenceUpdate(
          event.symbol_id,
          event.reference_price > 0 ? event.reference_price : event.price,
          event.event_ts_ns, event.seq_no);
      break;
    case SurveillanceEventKind::kSessionPhaseChange:
      HandleSessionPhaseChange(event);
      break;
    case SurveillanceEventKind::kGap:
      ClearTaintedState();
      break;
    case SurveillanceEventKind::kTrade:
    case SurveillanceEventKind::kBookTop:
      if (IsAuctionPhase(event.session_phase)) {
        SymbolAuctionState& state =
            GetOrCreateSymbolState(event.symbol_id);
        SyncPhase(state, event.session_phase, event.event_ts_ns);
      } else if (SymbolAuctionState* state =
                     symbols_.Find(event.symbol_id)) {
        if (IsAuctionPhase(state->phase)) {
          SyncPhase(*state, event.session_phase, event.event_ts_ns);
        }
      }
      break;
  }
}

void AuctionDetector::SetReferencePrice(trading::SymbolId symbol_id,
                                        trading::Price ref_price,
                                        std::uint64_t ts_ns,
                                        trading::SeqNum seq_no) {
  HandleReferenceUpdate(symbol_id, ref_price, ts_ns, seq_no);
}

void AuctionDetector::Reset() {
  ClearTaintedState();
  alert_count_ = 0;
  next_alert_id_ = 0;
}

void AuctionDetector::ClearTaintedState() {
  symbols_.Clear();
  orders_.Clear();
  has_global_phase_ = false;
  global_phase_ = trading::SessionPhase::kContinuous;
}

std::size_t AuctionDetector::tracked_symbol_count() const noexcept {
  return symbols_.size();
}

std::size_t AuctionDetector::tracked_order_count() const noexcept {
  return orders_.size();
}

std::uint64_t AuctionDetector::alert_count() const noexcept {
  return alert_count_;
}

AuctionDetector::SymbolAuctionState&
AuctionDetector::GetOrCreateSymbolState(trading::SymbolId symbol_id) {
  return symbols_.GetOrCreateWithReset(
      symbol_id,
      [this] {
        SymbolAuctionState state;
        if (has_global_phase_) {
          state.phase = global_phase_;
          state.has_phase = true;
        }
        return state;
      },
      [this](SymbolAuctionState& state) {
        ClearBook(state);
        state.Reset();
      });
}

void AuctionDetector::ClearBook(SymbolAuctionState& state) {
  for (const AuctionOrder& order : state.book_list) {
    AuctionOrder* meta = orders_.Find(order.order_id);
    if (meta != nullptr && meta->account_id == order.account_id &&
        meta->symbol_id == order.symbol_id) {
      orders_.Erase(order.order_id);
    }
  }
  state.book.clear();
  state.book_list.clear();
  state.has_pending_cancel = false;
}

void AuctionDetector::EraseBookEntry(SymbolAuctionState& state,
                                     trading::OrderId order_id) {
  auto it = state.book.find(order_id);
  if (it == state.book.end()) {
    return;
  }
  state.book_list.erase(it->second);
  state.book.erase(it);
}

void AuctionDetector::RemoveOrderFromSymbolBook(trading::SymbolId symbol_id,
                                                trading::OrderId order_id) {
  SymbolAuctionState* state = symbols_.Find(symbol_id);
  if (state != nullptr) {
    EraseBookEntry(*state, order_id);
  }
}

void AuctionDetector::SyncPhase(SymbolAuctionState& state,
                                trading::SessionPhase new_phase,
                                std::uint64_t ts_ns) {
  if (state.has_phase && state.phase == new_phase) {
    return;
  }
  const bool old_auction = IsAuctionPhase(state.phase);
  const bool new_auction = IsAuctionPhase(new_phase);

  if (old_auction && state.phase != new_phase) {
    ClearBook(state);
  }

  if (new_auction && (!old_auction || state.phase != new_phase)) {
    const trading::Price anchor =
        state.current_ref_price > 0 ? state.current_ref_price
                                    : state.baseline_ref_price;
    state.baseline_ref_price = anchor;
    state.prev_ref_price = anchor;
    state.has_external_ref = false;
    state.external_ref_price = 0;
  } else if (old_auction && !new_auction) {
    const trading::Price anchor =
        state.current_ref_price > 0 ? state.current_ref_price
                                    : state.baseline_ref_price;
    state.baseline_ref_price = anchor;
    state.prev_ref_price = anchor;
    state.has_external_ref = false;
    state.external_ref_price = 0;
  }

  state.phase = new_phase;
  state.has_phase = true;
  state.last_ts_ns = std::max(state.last_ts_ns, ts_ns);
}

trading::Price AuctionDetector::EstimateIndicativePrice(
    const SymbolAuctionState& state) const {
  if (state.book.empty()) {
    return 0;
  }

  std::map<trading::Price, std::uint64_t> buy_levels;
  std::map<trading::Price, std::uint64_t> sell_levels;
  for (const AuctionOrder& order : state.book_list) {
    if (order.price <= 0 || order.qty <= 0) {
      continue;
    }
    const auto qty = static_cast<std::uint64_t>(order.qty);
    if (order.side == trading::Side::kBuy) {
      auto& level = buy_levels[order.price];
      level = SatAdd(level, qty);
    } else {
      auto& level = sell_levels[order.price];
      level = SatAdd(level, qty);
    }
  }
  if (buy_levels.empty() || sell_levels.empty()) {
    return 0;
  }
  if (buy_levels.rbegin()->first < sell_levels.begin()->first) {
    return 0;
  }

  std::vector<trading::Price> buy_prices;
  std::vector<std::uint64_t> buy_suffix;
  buy_prices.reserve(buy_levels.size());
  buy_suffix.resize(buy_levels.size());
  for (const auto& level : buy_levels) {
    buy_prices.push_back(level.first);
  }
  {
    std::uint64_t acc = 0;
    for (std::size_t i = buy_prices.size(); i > 0; --i) {
      acc = SatAdd(acc, buy_levels[buy_prices[i - 1]]);
      buy_suffix[i - 1] = acc;
    }
  }

  std::vector<trading::Price> sell_prices;
  std::vector<std::uint64_t> sell_prefix;
  sell_prices.reserve(sell_levels.size());
  sell_prefix.resize(sell_levels.size());
  {
    std::uint64_t acc = 0;
    std::size_t idx = 0;
    for (const auto& level : sell_levels) {
      sell_prices.push_back(level.first);
      acc = SatAdd(acc, level.second);
      sell_prefix[idx++] = acc;
    }
  }

  std::vector<trading::Price> candidates;
  candidates.reserve(buy_prices.size() + sell_prices.size());
  candidates.insert(candidates.end(), buy_prices.begin(), buy_prices.end());
  candidates.insert(candidates.end(), sell_prices.begin(), sell_prices.end());
  std::sort(candidates.begin(), candidates.end());
  candidates.erase(std::unique(candidates.begin(), candidates.end()),
                   candidates.end());

  const trading::Price anchor =
      state.prev_ref_price > 0
          ? state.prev_ref_price
          : (state.baseline_ref_price > 0 ? state.baseline_ref_price
                                          : state.current_ref_price);

  bool found = false;
  trading::Price best_price = 0;
  std::uint64_t best_volume = 0;
  std::uint64_t best_imbalance = 0;

  for (trading::Price price : candidates) {
    const auto buy_it =
        std::lower_bound(buy_prices.begin(), buy_prices.end(), price);
    const std::uint64_t demand =
        buy_it == buy_prices.end()
            ? 0
            : buy_suffix[static_cast<std::size_t>(
                  buy_it - buy_prices.begin())];

    const auto sell_it =
        std::upper_bound(sell_prices.begin(), sell_prices.end(), price);
    const std::uint64_t supply =
        sell_it == sell_prices.begin()
            ? 0
            : sell_prefix[static_cast<std::size_t>(
                  sell_it - sell_prices.begin() - 1)];

    const std::uint64_t volume = std::min(demand, supply);
    if (volume == 0) {
      continue;
    }
    const std::uint64_t imbalance =
        demand > supply ? demand - supply : supply - demand;

    bool better = false;
    if (!found) {
      better = true;
    } else if (volume > best_volume) {
      better = true;
    } else if (volume == best_volume) {
      if (imbalance < best_imbalance) {
        better = true;
      } else if (imbalance == best_imbalance) {
        if (anchor > 0) {
          const trading::Price dist =
              price > anchor ? price - anchor : anchor - price;
          const trading::Price best_dist =
              best_price > anchor ? best_price - anchor
                                  : anchor - best_price;
          if (dist < best_dist) {
            better = true;
          }
        }
      }
    }

    if (better) {
      found = true;
      best_price = price;
      best_volume = volume;
      best_imbalance = imbalance;
    }
  }

  return found ? best_price : 0;
}

trading::Price AuctionDetector::EffectiveRefPrice(
    const SymbolAuctionState& state) const {
  if (state.has_external_ref && state.external_ref_price > 0) {
    return state.external_ref_price;
  }
  if (config_.use_estimated_ref_price_fallback) {
    return EstimateIndicativePrice(state);
  }
  return 0;
}

void AuctionDetector::HandleOrderNew(const SurveillanceEvent& event) {
  if (config_.max_symbols == 0 || config_.max_orders == 0 ||
      config_.max_orders_per_symbol == 0) {
    return;
  }
  if (event.account_id == 0 ||
      event.order_type != trading::OrderType::kLimit || event.price <= 0 ||
      event.qty <= 0) {
    return;
  }

  if (!IsAuctionPhase(event.session_phase)) {
    if (SymbolAuctionState* state = symbols_.Find(event.symbol_id)) {
      if (IsAuctionPhase(state->phase)) {
        SyncPhase(*state, event.session_phase, event.event_ts_ns);
      }
    }
    return;
  }

  SymbolAuctionState& state = GetOrCreateSymbolState(event.symbol_id);
  SyncPhase(state, event.session_phase, event.event_ts_ns);

  AuctionOrder order{};
  order.order_id = event.order_id;
  order.account_id = event.account_id;
  order.symbol_id = event.symbol_id;
  order.side = event.side;
  order.price = event.price;
  order.qty = event.qty;
  order.submit_ts_ns = event.event_ts_ns;
  order.seq_no = event.seq_no;

  auto existing = state.book.find(event.order_id);
  if (existing != state.book.end()) {
    *existing->second = order;
  } else {
    while (state.book_list.size() >= config_.max_orders_per_symbol) {
      const AuctionOrder victim = state.book_list.front();
      state.book.erase(victim.order_id);
      state.book_list.pop_front();
      AuctionOrder* victim_meta = orders_.Find(victim.order_id);
      if (victim_meta != nullptr &&
          victim_meta->account_id == victim.account_id &&
          victim_meta->symbol_id == victim.symbol_id) {
        orders_.Erase(victim.order_id);
      }
    }
    state.book_list.push_back(order);
    state.book.emplace(event.order_id, std::prev(state.book_list.end()));
  }

  const AuctionOrder* existing_meta = orders_.Find(event.order_id);
  if (existing_meta != nullptr) {
    if (existing_meta->symbol_id != event.symbol_id) {
      RemoveOrderFromSymbolBook(existing_meta->symbol_id, event.order_id);
    }
  } else if (orders_.size() >= config_.max_orders) {
    const auto* victim = orders_.PeekOldest();
    if (victim != nullptr) {
      RemoveOrderFromSymbolBook(victim->second.symbol_id,
                                victim->second.order_id);
    }
  }

  orders_.Insert(event.order_id, order);
  state.last_ts_ns = std::max(state.last_ts_ns, event.event_ts_ns);
}

void AuctionDetector::HandleOrderCancel(const SurveillanceEvent& event) {
  if (config_.max_symbols == 0 || config_.max_orders == 0 ||
      config_.max_orders_per_symbol == 0) {
    return;
  }
  if (event.account_id == 0) {
    return;
  }

  if (!IsAuctionPhase(event.session_phase)) {
    if (SymbolAuctionState* state = symbols_.Find(event.symbol_id)) {
      if (IsAuctionPhase(state->phase)) {
        SyncPhase(*state, event.session_phase, event.event_ts_ns);
      }
    }
    AuctionOrder* meta = orders_.Find(event.order_id);
    if (meta != nullptr && meta->account_id == event.account_id &&
        meta->symbol_id == event.symbol_id) {
      orders_.Erase(event.order_id);
    }
    return;
  }

  AuctionOrder* meta = orders_.Find(event.order_id);
  if (meta == nullptr || meta->account_id != event.account_id ||
      meta->symbol_id != event.symbol_id) {
    return;
  }
  const AuctionOrder order = *meta;

  SymbolAuctionState& state = GetOrCreateSymbolState(event.symbol_id);
  SyncPhase(state, event.session_phase, event.event_ts_ns);

  const trading::Price before_ref = EffectiveRefPrice(state);

  orders_.Erase(event.order_id);
  EraseBookEntry(state, event.order_id);

  const trading::Price after_ref = EffectiveRefPrice(state);
  state.last_ts_ns = std::max(state.last_ts_ns, event.event_ts_ns);

  if (order.qty < config_.min_inducing_order_qty) {
    return;
  }

  bool fired = false;
  if (before_ref > 0 && after_ref > 0) {
    const double move_bps =
        std::fabs(static_cast<double>(after_ref - before_ref)) /
        static_cast<double>(before_ref) * 10000.0;
    if (std::isfinite(move_bps) &&
        move_bps >= config_.min_ref_price_drop_bps) {
      EmitAlert(order.account_id, event.symbol_id, event.event_ts_ns,
                order.seq_no, event.seq_no, move_bps, order.side, order.qty,
                before_ref, after_ref, false);
      fired = true;
    }
  }

  state.pending = PendingCancel{order.account_id,
                                order.qty,
                                order.side,
                                event.event_ts_ns,
                                order.seq_no,
                                before_ref,
                                event.seq_no};
  state.has_pending_cancel = !fired && before_ref > 0;
}

void AuctionDetector::HandleOrderReject(const SurveillanceEvent& event) {
  if (config_.max_symbols == 0 || config_.max_orders == 0 ||
      config_.max_orders_per_symbol == 0) {
    return;
  }
  if (event.account_id == 0) {
    return;
  }
  if (!IsAuctionPhase(event.session_phase)) {
    if (SymbolAuctionState* state = symbols_.Find(event.symbol_id)) {
      if (IsAuctionPhase(state->phase)) {
        SyncPhase(*state, event.session_phase, event.event_ts_ns);
      }
    }
  }

  AuctionOrder* meta = orders_.Find(event.order_id);
  if (meta == nullptr || meta->account_id != event.account_id ||
      meta->symbol_id != event.symbol_id) {
    return;
  }
  orders_.Erase(event.order_id);
  SymbolAuctionState* state = symbols_.Find(event.symbol_id);
  if (state != nullptr) {
    auto book_it = state->book.find(event.order_id);
    if (book_it != state->book.end() &&
        book_it->second->account_id == event.account_id) {
      state->book_list.erase(book_it->second);
      state->book.erase(book_it);
    }
  }
}

void AuctionDetector::HandleSessionPhaseChange(
    const SurveillanceEvent& event) {
  if (event.symbol_id == 0) {
    has_global_phase_ = true;
    global_phase_ = event.session_phase;
    symbols_.ForEach([&](trading::SymbolId, SymbolAuctionState& state) {
      SyncPhase(state, event.session_phase, event.event_ts_ns);
    });
    return;
  }
  SymbolAuctionState& state = GetOrCreateSymbolState(event.symbol_id);
  SyncPhase(state, event.session_phase, event.event_ts_ns);
}

void AuctionDetector::HandleReferenceUpdate(trading::SymbolId symbol_id,
                                            trading::Price ref_price,
                                            std::uint64_t ts_ns,
                                            trading::SeqNum seq_no) {
  if (config_.max_symbols == 0 || config_.max_orders == 0 ||
      config_.max_orders_per_symbol == 0) {
    return;
  }
  if (ref_price <= 0) {
    return;
  }

  SymbolAuctionState& state = GetOrCreateSymbolState(symbol_id);
  if (state.current_ref_price > 0) {
    state.prev_ref_price = state.current_ref_price;
  } else if (state.baseline_ref_price > 0) {
    state.prev_ref_price = state.baseline_ref_price;
  }
  if (state.baseline_ref_price <= 0) {
    state.baseline_ref_price = ref_price;
  }
  state.current_ref_price = ref_price;
  state.external_ref_price = ref_price;
  state.has_external_ref = true;
  state.last_ts_ns = std::max(state.last_ts_ns, ts_ns);

  if (!state.has_pending_cancel) {
    return;
  }
  const PendingCancel pending = state.pending;
  if (ts_ns < pending.ts_ns) {
    return;
  }
  if (ts_ns - pending.ts_ns > config_.late_cancel_window_ns) {
    state.has_pending_cancel = false;
    return;
  }
  if (pending.before_ref <= 0) {
    return;
  }
  const double move_bps =
      std::fabs(static_cast<double>(ref_price - pending.before_ref)) /
      static_cast<double>(pending.before_ref) * 10000.0;
  if (!std::isfinite(move_bps) ||
      move_bps < config_.min_ref_price_drop_bps) {
    return;
  }
  const std::uint64_t end_seq =
      seq_no != 0 ? seq_no : pending.cancel_seq_no;
  EmitAlert(pending.account_id, symbol_id, ts_ns, pending.seq_no, end_seq,
            move_bps, pending.side, pending.qty, pending.before_ref,
            ref_price, true);
  state.has_pending_cancel = false;
}

void AuctionDetector::EmitAlert(trading::AccountId account_id,
                                trading::SymbolId symbol_id,
                                std::uint64_t ts_ns,
                                std::uint64_t evidence_start,
                                std::uint64_t evidence_end, double move_bps,
                                trading::Side side, trading::Qty qty,
                                trading::Price before_ref,
                                trading::Price after_ref,
                                bool from_ref_update) {
  AlertEvent alert{};
  alert.ts_ns = ts_ns;
  alert.rule = RuleKind::kAuctionManipulation;
  const double critical_threshold = config_.min_ref_price_drop_bps * 2.0;
  alert.severity = move_bps >= critical_threshold ? Severity::kCritical
                                                  : Severity::kHigh;
  alert.account_id = account_id;
  alert.counterparty_id = 0;
  alert.symbol_id = symbol_id;
  alert.evidence_seq_start = evidence_start;
  alert.evidence_seq_end = evidence_end;
  alert.suppressed_count = 0;
  alert.reserved = 0;
  alert.score = move_bps;

  char summary[128];
  std::snprintf(summary, sizeof(summary),
                "auction_cancel side=%s qty=%lld move_bps=%.1f before=%lld "
                "after=%lld src=%s",
                side == trading::Side::kBuy ? "buy" : "sell",
                static_cast<long long>(qty), move_bps,
                static_cast<long long>(before_ref),
                static_cast<long long>(after_ref),
                from_ref_update ? "ref_update" : "book_remove");
  CopySummary(alert, summary);

  PublishAlert(alert);
}

void AuctionDetector::PublishAlert(AlertEvent& alert) {
  alert.alert_id = next_alert_id_++;
  ++alert_count_;
  if (sink_ != nullptr) {
    sink_->OnAlert(alert);
  }
}

}  // namespace surveillance
