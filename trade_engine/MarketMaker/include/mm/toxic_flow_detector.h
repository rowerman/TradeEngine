#pragma once

#include <cstdint>

#include "gateway/protocol/md_wire.h"
#include "mm/local_book_mirror.h"

namespace mm {

struct ToxicFlowConfig {
  double ofi_ema_alpha{0.2};           // (0, 1] EMA weight for OFI
  double tfi_ema_alpha{0.2};           // (0, 1] EMA weight for TFI
  double ofi_widen_threshold{50.0};    // |ofi_ema| above this widens spread
  double ofi_pull_threshold{200.0};    // |ofi_ema| above this pulls threatened side
  double tfi_widen_threshold{30.0};    // |tfi_ema| above this widens spread
  double tfi_pull_threshold{120.0};    // |tfi_ema| above this pulls threatened side
  double max_extra_spread_bps{50.0};   // cap on extra spread widening
  // bps added per unit above a widen threshold; OFI and TFI use max, not sum.
  double widen_bps_per_unit{0.1};
  std::uint64_t decay_half_life_ns{0};  // 0 = pure event-driven EMA
};

struct ToxicFlowSignal {
  double ofi_last{0.0};            // last single-step OFI (positive = buying pressure)
  double ofi_ema{0.0};             // smoothed OFI (strictly from book updates)
  double tfi_last{0.0};            // last signed trade qty (positive = aggressive buy)
  double tfi_ema{0.0};             // smoothed TFI (strictly from TradeMessage)
  double extra_spread_bps{0.0};    // max(ofi_widen, tfi_widen), capped
  bool pull_bid{false};            // selling pressure threatens resting bids
  bool pull_ask{false};            // buying pressure threatens resting asks
  bool ofi_triggered{false};
  bool tfi_triggered{false};
};

// Single-threaded, allocation-free toxic-flow detector.
//
// OFI (top-of-book Cont-Kukanov-Stoikov order flow imbalance) and TFI
// (signed aggressor trade flow imbalance) are maintained as strictly
// independent signals: OnBookUpdate never mutates TFI state and OnTrade
// never mutates OFI state, and extra spread uses max(OFI, TFI) rather than
// their sum so a single aggressive sweep is never double-counted.
class ToxicFlowDetector {
 public:
  explicit ToxicFlowDetector(ToxicFlowConfig config = {}) noexcept;

  // Updates only OFI state. Invalid/crossed/missing book is ignored without
  // mutating prior book or OFI state.
  void OnBookUpdate(const TopOfBook& top, std::uint64_t now_ns) noexcept;

  // Updates only TFI state. Invalid trades (qty <= 0 or bad side) are ignored
  // without mutating TFI state.
  void OnTrade(const gateway::wire::TradeMessage& trade) noexcept;

  void Reset() noexcept;

  [[nodiscard]] ToxicFlowSignal signal() const noexcept;
  [[nodiscard]] const ToxicFlowConfig& config() const noexcept {
    return config_;
  }

 private:
  ToxicFlowConfig config_;
  bool has_prev_book_{false};
  trading::Price prev_bid_price_{0};
  trading::Qty prev_bid_qty_{0};
  trading::Price prev_ask_price_{0};
  trading::Qty prev_ask_qty_{0};
  bool has_tfi_sample_{false};
  double ofi_last_{0.0};
  double ofi_ema_{0.0};
  double tfi_last_{0.0};
  double tfi_ema_{0.0};
  std::uint64_t last_ofi_ns_{0};
  std::uint64_t last_tfi_ns_{0};
};

}  // namespace mm
