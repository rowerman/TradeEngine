#include "surveillance/detectors/momentum_detector.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <limits>

namespace surveillance {

MomentumIgnitionDetector::MomentumIgnitionDetector(
    MomentumIgnitionConfig config, ISurveillanceSink* sink)
    : config_(config),
      sink_(sink),
      accounts_(config_.max_accounts),
      symbols_(config_.max_symbols) {
  if (!std::isfinite(config_.min_price_move_bps) ||
      config_.min_price_move_bps < 0.0) {
    config_.min_price_move_bps = 100.0;
  }
  if (!std::isfinite(config_.min_reversal_ratio) ||
      config_.min_reversal_ratio < 0.0) {
    config_.min_reversal_ratio = 0.5;
  }
  if (config_.min_ignition_qty < 0) {
    config_.min_ignition_qty = 0;
  }
}

void MomentumIgnitionDetector::OnEvent(const SurveillanceEvent& event) {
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

void MomentumIgnitionDetector::Reset() {
  ClearTaintedState();
  alert_count_ = 0;
  next_alert_id_ = 0;
}

void MomentumIgnitionDetector::ClearTaintedState() {
  accounts_.Clear();
  symbols_.Clear();
}

std::size_t MomentumIgnitionDetector::tracked_account_count() const noexcept {
  return accounts_.size();
}

std::size_t MomentumIgnitionDetector::tracked_symbol_count() const noexcept {
  return symbols_.size();
}

std::uint64_t MomentumIgnitionDetector::alert_count() const noexcept {
  return alert_count_;
}

MomentumIgnitionDetector::AccountState&
MomentumIgnitionDetector::GetOrCreateAccountState(
    const AccountSymbolKey& key) {
  return accounts_.GetOrCreateWithReset(
      key, [] { return AccountState{}; },
      [](AccountState& state) noexcept { state.Reset(); });
}

MomentumIgnitionDetector::SymbolState&
MomentumIgnitionDetector::GetOrCreateSymbolState(trading::SymbolId symbol_id) {
  return symbols_.GetOrCreateWithReset(
      symbol_id, [] { return SymbolState{}; },
      [](SymbolState& state) noexcept { state.Reset(); });
}

std::uint64_t MomentumIgnitionDetector::AbsU64(std::int64_t value) noexcept {
  if (value >= 0) {
    return static_cast<std::uint64_t>(value);
  }
  // Negate via unsigned to avoid UB on INT64_MIN.
  return static_cast<std::uint64_t>(-(value + 1)) + 1;
}

std::int64_t MomentumIgnitionDetector::SaturatingAddSigned(
    std::int64_t a, std::int64_t b) noexcept {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  if (b > 0 && a > kMax - b) {
    return kMax;
  }
  if (b < 0 && a < kMin - b) {
    return kMin;
  }
  return a + b;
}

std::uint64_t MomentumIgnitionDetector::SaturatingAddU64(
    std::uint64_t a, std::uint64_t b) noexcept {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  return b > kMax - a ? kMax : a + b;
}

bool MomentumIgnitionDetector::UpdateSymbolPrice(
    SymbolState& state, const SurveillanceEvent& event,
    trading::Price& baseline_price) {
  if (event.event_ts_ns > state.watermark_ts_ns) {
    state.watermark_ts_ns = event.event_ts_ns;
  }
  const std::uint64_t watermark = state.watermark_ts_ns;
  const bool late =
      event.event_ts_ns < watermark &&
      watermark - event.event_ts_ns > config_.ignition_window_ns;

  while (!state.samples.empty() &&
         watermark - state.samples.front().ts_ns >
             config_.ignition_window_ns) {
    state.samples.pop_front();
  }

  if (late) {
    baseline_price =
        state.samples.empty() ? event.price : state.samples.back().price;
    return false;
  }

  if (config_.max_trades_per_symbol_window == 0) {
    baseline_price = event.price;
    return true;
  }

  PriceSample sample;
  sample.ts_ns = event.event_ts_ns;
  sample.price = event.price;

  auto pos = state.samples.end();
  while (pos != state.samples.begin()) {
    auto prev = pos;
    --prev;
    if (prev->ts_ns <= sample.ts_ns) {
      break;
    }
    pos = prev;
  }
  baseline_price = (pos == state.samples.begin()) ? event.price
                                                  : std::prev(pos)->price;
  state.samples.insert(pos, sample);
  while (state.samples.size() > config_.max_trades_per_symbol_window) {
    state.samples.pop_front();
  }
  return true;
}

double MomentumIgnitionDetector::ComputeImpactBps(
    std::int8_t direction, trading::Price start_price,
    trading::Price peak_price) noexcept {
  if (start_price <= 0) {
    return 0.0;
  }
  const double start = static_cast<double>(start_price);
  const double peak = static_cast<double>(peak_price);
  const double favorable = direction > 0 ? peak - start : start - peak;
  if (!(favorable > 0.0)) {
    return 0.0;
  }
  return favorable / start * 10000.0;
}

bool MomentumIgnitionDetector::IsMoreFavorable(
    std::int8_t direction, trading::Price price,
    trading::Price peak_price) noexcept {
  return direction > 0 ? price > peak_price : price < peak_price;
}

void MomentumIgnitionDetector::StartPhase(IgnitionPhase& phase,
                                          std::int8_t direction,
                                          trading::Qty qty,
                                          const SurveillanceEvent& event,
                                          trading::Price baseline_price) {
  phase.Reset();
  phase.active = true;
  phase.direction = direction;
  phase.start_ts_ns = event.event_ts_ns;
  phase.start_price =
      baseline_price > 0 ? baseline_price : event.price;
  phase.start_seq_no = event.seq_no;
  phase.peak_signed_qty =
      direction > 0 ? static_cast<std::int64_t>(qty)
                    : -static_cast<std::int64_t>(qty);
  phase.peak_price = event.price;
  phase.peak_ts_ns = event.event_ts_ns;
  phase.reversed_qty = 0;
  phase.impact_bps =
      ComputeImpactBps(phase.direction, phase.start_price, phase.peak_price);
  const std::uint64_t min_qty = static_cast<std::uint64_t>(
      config_.min_ignition_qty > 0 ? config_.min_ignition_qty : 0);
  if (phase.impact_bps >= config_.min_price_move_bps &&
      AbsU64(phase.peak_signed_qty) >= min_qty) {
    phase.qualified = true;
  }
}

void MomentumIgnitionDetector::HandleTrade(const SurveillanceEvent& event) {
  if (event.qty <= 0 || event.price <= 0) {
    return;
  }

  SymbolState& symbol_state = GetOrCreateSymbolState(event.symbol_id);
  trading::Price baseline_price = event.price;
  const bool price_accepted =
      UpdateSymbolPrice(symbol_state, event, baseline_price);

  if (event.account_id != 0 && event.account_id == event.counterparty_id) {
    return;
  }

  const std::int64_t signed_aggressor =
      event.side == trading::Side::kBuy ? event.qty : -event.qty;

  if (event.account_id != 0) {
    ProcessParty(event.account_id, event.symbol_id, signed_aggressor, true,
                 event, baseline_price, price_accepted);
  }
  if (event.counterparty_id != 0) {
    ProcessParty(event.counterparty_id, event.symbol_id, -signed_aggressor,
                 false, event, baseline_price, price_accepted);
  }
}

void MomentumIgnitionDetector::ProcessParty(
    trading::AccountId account_id, trading::SymbolId symbol_id,
    std::int64_t signed_qty, bool is_aggressor,
    const SurveillanceEvent& event, trading::Price baseline_price,
    bool price_accepted) {
  if (account_id == 0 || signed_qty == 0) {
    return;
  }

  const AccountSymbolKey key{account_id, symbol_id};
  AccountState& state = GetOrCreateAccountState(key);
  state.net_position = SaturatingAddSigned(state.net_position, signed_qty);

  if (!price_accepted) {
    return;
  }

  const std::int8_t trade_direction = signed_qty > 0 ? 1 : -1;
  const trading::Qty magnitude = static_cast<trading::Qty>(
      std::min<std::uint64_t>(
          AbsU64(signed_qty),
          static_cast<std::uint64_t>(
              std::numeric_limits<trading::Qty>::max())));
  IgnitionPhase& phase = state.phase;

  if (phase.active) {
    if (event.event_ts_ns < phase.start_ts_ns) {
      return;
    }
    if (!phase.qualified) {
      if (event.event_ts_ns - phase.start_ts_ns > config_.ignition_window_ns) {
        phase.Reset();
      }
    } else if (event.event_ts_ns >= phase.peak_ts_ns) {
      if (event.event_ts_ns - phase.peak_ts_ns > config_.reversal_window_ns) {
        phase.Reset();
      }
    } else {
      return;
    }
  }

  if (!phase.active) {
    if (is_aggressor) {
      StartPhase(phase, trade_direction, magnitude, event, baseline_price);
    }
    return;
  }

  if (!phase.qualified) {
    if (trade_direction != phase.direction || !is_aggressor) {
      return;
    }
    if (event.event_ts_ns - phase.start_ts_ns > config_.ignition_window_ns) {
      return;
    }
    const std::int64_t delta =
        phase.direction > 0 ? magnitude : -magnitude;
    phase.peak_signed_qty =
        SaturatingAddSigned(phase.peak_signed_qty, delta);
    if (IsMoreFavorable(phase.direction, event.price, phase.peak_price)) {
      phase.peak_price = event.price;
      phase.peak_ts_ns = event.event_ts_ns;
    }
    phase.impact_bps =
        ComputeImpactBps(phase.direction, phase.start_price, phase.peak_price);
    const std::uint64_t min_qty = static_cast<std::uint64_t>(
        config_.min_ignition_qty > 0 ? config_.min_ignition_qty : 0);
    if (phase.impact_bps >= config_.min_price_move_bps &&
        AbsU64(phase.peak_signed_qty) >= min_qty) {
      phase.qualified = true;
      phase.peak_ts_ns = event.event_ts_ns;
    }
    return;
  }

  if (trade_direction == phase.direction) {
    if (!is_aggressor) {
      return;
    }
    // Ignition continues to build while still inside the ignition window.
    if (event.event_ts_ns - phase.start_ts_ns > config_.ignition_window_ns) {
      return;
    }
    const std::int64_t delta =
        phase.direction > 0 ? magnitude : -magnitude;
    phase.peak_signed_qty =
        SaturatingAddSigned(phase.peak_signed_qty, delta);
    if (IsMoreFavorable(phase.direction, event.price, phase.peak_price)) {
      phase.peak_price = event.price;
      phase.peak_ts_ns = event.event_ts_ns;
    }
    phase.impact_bps =
        ComputeImpactBps(phase.direction, phase.start_price, phase.peak_price);
    return;
  }

  phase.reversed_qty =
      SaturatingAddU64(phase.reversed_qty,
                       static_cast<std::uint64_t>(magnitude));
  const double peak_magnitude =
      static_cast<double>(AbsU64(phase.peak_signed_qty));
  const double required = config_.min_reversal_ratio * peak_magnitude;
  if (static_cast<double>(phase.reversed_qty) >= required) {
    EmitAlert(account_id, symbol_id, phase, event);
    phase.Reset();
  }
}

void MomentumIgnitionDetector::EmitAlert(trading::AccountId account_id,
                                         trading::SymbolId symbol_id,
                                         const IgnitionPhase& phase,
                                         const SurveillanceEvent& event) {
  AlertEvent alert{};
  alert.alert_id = next_alert_id_++;
  alert.ts_ns = event.event_ts_ns;
  alert.rule = RuleKind::kMomentumIgnition;
  alert.severity =
      phase.impact_bps >= config_.min_price_move_bps * 2.0
          ? Severity::kCritical
          : Severity::kHigh;
  alert.account_id = account_id;
  alert.counterparty_id = 0;
  alert.symbol_id = symbol_id;
  alert.evidence_seq_start = phase.start_seq_no;
  alert.evidence_seq_end = event.seq_no >= phase.start_seq_no
                               ? event.seq_no
                               : phase.start_seq_no;
  alert.suppressed_count = 0;
  alert.reserved = 0;
  alert.score = phase.impact_bps;

  char summary[128];
  std::snprintf(
      summary, sizeof(summary),
      "momentum_ignition dir=%s impact_bps=%.1f peak_qty=%llu reversed=%llu",
      phase.direction > 0 ? "buy" : "sell", phase.impact_bps,
      static_cast<unsigned long long>(AbsU64(phase.peak_signed_qty)),
      static_cast<unsigned long long>(phase.reversed_qty));
  CopySummary(alert, summary);

  ++alert_count_;
  if (sink_ != nullptr) {
    sink_->OnAlert(alert);
  }
}

}  // namespace surveillance
