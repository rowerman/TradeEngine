#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>

#include "surveillance/event_adapter.h"
#include "surveillance/types.h"
#include "surveillance/window_state.h"

namespace surveillance {

struct MomentumIgnitionConfig {
  // Rolling event-time window measuring aggressive price impact.
  std::uint64_t ignition_window_ns{30'000'000'000ULL};
  // Max event-time window after the ignition peak for the account to unwind.
  std::uint64_t reversal_window_ns{60'000'000'000ULL};
  // Minimum favorable price impact in basis points.
  double min_price_move_bps{100.0};
  // Minimum aggressive net volume built during the ignition phase.
  trading::Qty min_ignition_qty{500};
  // Fraction of peak ignition net position that must be reversed.
  double min_reversal_ratio{0.5};
  // Global LRU hard cap for per-(account_id, symbol_id) state.
  std::size_t max_accounts{16384};
  // Global LRU hard cap for per-symbol price history.
  std::size_t max_symbols{4096};
  // Bounded per-symbol price sample deque.
  std::size_t max_trades_per_symbol_window{256};
};

// Deterministic, event-timestamp-driven momentum ignition detector.
//
// Tracks per-symbol rolling trade prices and per-(account, symbol) net
// positions. An ignition phase starts when an account aggressively trades in a
// direction, accumulates its signed volume and favorable price impact over
// ignition_window_ns, and qualifies once both min_price_move_bps and
// min_ignition_qty are satisfied. A qualified phase emits an alert once the
// account subsequently reverses at least min_reversal_ratio of its peak signed
// position within reversal_window_ns of the peak (as aggressor or maker).
//
// One-sided accumulation without reversal never alerts. Stale phases expire
// cleanly on event timestamps. No wall or monotonic clocks are consulted.
// Not thread-safe.
class MomentumIgnitionDetector {
 public:
  explicit MomentumIgnitionDetector(MomentumIgnitionConfig config = {},
                                    ISurveillanceSink* sink = nullptr);

  void OnEvent(const SurveillanceEvent& event);

  // Full reset: clears tracked state, alert counters and next alert id.
  void Reset();

  // Clears tainted state after a data gap while preserving alert_count_ and
  // next_alert_id_ monotonically.
  void ClearTaintedState();

  [[nodiscard]] std::size_t tracked_account_count() const noexcept;
  [[nodiscard]] std::size_t tracked_symbol_count() const noexcept;
  [[nodiscard]] std::uint64_t alert_count() const noexcept;
  [[nodiscard]] const MomentumIgnitionConfig& config() const noexcept {
    return config_;
  }

 private:
  struct AccountSymbolKey {
    trading::AccountId account_id{0};
    trading::SymbolId symbol_id{0};
    bool operator==(const AccountSymbolKey&) const = default;
  };

  struct AccountSymbolKeyHash {
    std::size_t operator()(const AccountSymbolKey& key) const noexcept {
      const std::size_t h1 = std::hash<trading::AccountId>{}(key.account_id);
      const std::size_t h2 = std::hash<trading::SymbolId>{}(key.symbol_id);
      constexpr std::size_t kMix =
          static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
      return h1 ^ (h2 + kMix + (h1 << 6) + (h1 >> 2));
    }
  };

  struct PriceSample {
    std::uint64_t ts_ns{0};
    trading::Price price{0};
  };

  struct SymbolState {
    std::deque<PriceSample> samples;
    std::uint64_t watermark_ts_ns{0};

    void Reset() noexcept {
      samples.clear();
      watermark_ts_ns = 0;
    }
  };

  struct IgnitionPhase {
    bool active{false};
    bool qualified{false};
    std::int8_t direction{0};
    std::uint64_t start_ts_ns{0};
    trading::Price start_price{0};
    trading::SeqNum start_seq_no{0};
    std::int64_t peak_signed_qty{0};
    trading::Price peak_price{0};
    std::uint64_t peak_ts_ns{0};
    double impact_bps{0.0};
    std::uint64_t reversed_qty{0};

    void Reset() noexcept { *this = IgnitionPhase{}; }
  };

  struct AccountState {
    std::int64_t net_position{0};
    IgnitionPhase phase;

    void Reset() noexcept {
      net_position = 0;
      phase.Reset();
    }
  };

  void HandleTrade(const SurveillanceEvent& event);
  void ProcessParty(trading::AccountId account_id, trading::SymbolId symbol_id,
                    std::int64_t signed_qty, bool is_aggressor,
                    const SurveillanceEvent& event, trading::Price baseline_price,
                    bool price_accepted);
  bool UpdateSymbolPrice(SymbolState& state, const SurveillanceEvent& event,
                         trading::Price& baseline_price);
  AccountState& GetOrCreateAccountState(const AccountSymbolKey& key);
  SymbolState& GetOrCreateSymbolState(trading::SymbolId symbol_id);

  void StartPhase(IgnitionPhase& phase, std::int8_t direction,
                  trading::Qty qty, const SurveillanceEvent& event,
                  trading::Price baseline_price);
  static double ComputeImpactBps(std::int8_t direction,
                                 trading::Price start_price,
                                 trading::Price peak_price) noexcept;
  static bool IsMoreFavorable(std::int8_t direction, trading::Price price,
                              trading::Price peak_price) noexcept;
  static std::uint64_t AbsU64(std::int64_t value) noexcept;
  static std::int64_t SaturatingAddSigned(std::int64_t a,
                                          std::int64_t b) noexcept;
  static std::uint64_t SaturatingAddU64(std::uint64_t a,
                                        std::uint64_t b) noexcept;

  void EmitAlert(trading::AccountId account_id, trading::SymbolId symbol_id,
                 const IgnitionPhase& phase,
                 const SurveillanceEvent& event);

  MomentumIgnitionConfig config_;
  ISurveillanceSink* sink_{nullptr};
  BoundedLruMap<AccountSymbolKey, AccountState, AccountSymbolKeyHash>
      accounts_;
  BoundedLruMap<trading::SymbolId, SymbolState> symbols_;
  std::uint64_t alert_count_{0};
  std::uint64_t next_alert_id_{0};
};

}  // namespace surveillance
