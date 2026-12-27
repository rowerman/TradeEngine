#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>

#include "surveillance/event_adapter.h"
#include "surveillance/types.h"
#include "surveillance/window_state.h"

namespace surveillance {

struct LayeringConfig {
  // Minimum distinct price levels stacked on the same side by the same
  // account on the same symbol.
  std::uint32_t min_price_levels{3};
  // Minimum qty per resting limit order to count as a layering leg.
  trading::Qty min_layer_order_qty{500};
  // Minimum combined qty across the canceled burst of distinct price levels.
  trading::Qty min_total_layer_qty{2000};
  // Max event-time window during which the layered orders are stacked.
  std::uint64_t stack_window_ns{10'000'000'000ULL};
  // Max event-time window in which the distinct price levels are canceled
  // together.
  std::uint64_t cancel_burst_window_ns{2'000'000'000ULL};
  // Optional window for an opposite-side fill triggering the batch cancel.
  std::uint64_t opposite_fill_window_ns{5'000'000'000ULL};
  // When true, require either an opposite-side fill by the same account or a
  // favorable top-of-book move during the burst. When false (default), a rapid
  // batch cancel of >= min_price_levels stacked large distinct price levels
  // itself triggers an alert.
  bool require_opposite_fill_or_move{false};
  // Global LRU hard cap for tracked resting orders.
  std::size_t max_tracked_orders{65536};
  // Global LRU hard cap for per-(account, symbol, side) layering state.
  std::size_t max_tracked_accounts{16384};
  // Global LRU hard cap for top-of-book state.
  std::size_t max_tracked_symbols{4096};
  // Bounded per-key recent cancel list.
  std::size_t max_recent_cancels_per_key{64};
};

// Deterministic, event-timestamp-driven layering detector.
//
// Resting limit orders of at least min_layer_order_qty are tracked per
// order_id. When such an order is canceled, the cancellation is appended to a
// bounded per-(account, symbol, side) recent-cancel deque ordered by cancel
// timestamp. Distinct price levels whose submits fall within stack_window_ns
// of the latest cancel and whose cancels fall within cancel_burst_window_ns
// are counted; once min_price_levels and min_total_layer_qty are satisfied
// (plus the optional opposite-fill/top-move condition) an alert is emitted.
//
// When an alert fires, the consumed recent-cancel burst is cleared so trailing
// legs of the same synchronous batch do not emit duplicate alerts. Late
// (out-of-window relative to the key's cancel watermark) cancels are ignored.
//
// No wall or monotonic clocks are consulted. Not thread-safe.
class LayeringDetector {
 public:
  explicit LayeringDetector(LayeringConfig config = {},
                            ISurveillanceSink* sink = nullptr);

  void OnEvent(const SurveillanceEvent& event);

  // Full reset: clears tracked state, alert counters and next alert id.
  void Reset();

  // Clears tainted state after a data gap while preserving alert_count_ and
  // next_alert_id_ monotonically.
  void ClearTaintedState();

  [[nodiscard]] std::size_t tracked_order_count() const noexcept;
  [[nodiscard]] std::size_t tracked_account_count() const noexcept;
  [[nodiscard]] std::size_t tracked_symbol_count() const noexcept;
  [[nodiscard]] std::uint64_t alert_count() const noexcept;
  [[nodiscard]] const LayeringConfig& config() const noexcept {
    return config_;
  }

 private:
  static constexpr std::size_t kMaxFillEventsPerState = 8;

  struct SymbolBookState {
    trading::Price best_bid{0};
    trading::Price best_ask{0};
    bool has_bid{false};
    bool has_ask{false};
  };

  struct TrackedOrder {
    std::uint64_t submit_ts_ns{0};
    trading::AccountId account_id{0};
    trading::SymbolId symbol_id{0};
    trading::Side side{trading::Side::kBuy};
    trading::Price price{0};
    trading::Qty qty{0};
    trading::SeqNum seq_no{0};
    trading::Price snapshot_best_bid{0};
    trading::Price snapshot_best_ask{0};
    bool has_snapshot_bid{false};
    bool has_snapshot_ask{false};
  };

  struct CancelLeg {
    trading::Price price{0};
    trading::Qty qty{0};
    std::uint64_t submit_ts_ns{0};
    std::uint64_t cancel_ts_ns{0};
    trading::SeqNum submit_seq_no{0};
    trading::SeqNum cancel_seq_no{0};
    trading::Price snapshot_best_bid{0};
    trading::Price snapshot_best_ask{0};
    bool has_snapshot_bid{false};
    bool has_snapshot_ask{false};
  };

  struct AccountSymbolSideKey {
    trading::AccountId account_id{0};
    trading::SymbolId symbol_id{0};
    trading::Side side{trading::Side::kBuy};
    bool operator==(const AccountSymbolSideKey&) const = default;
  };

  struct AccountSymbolSideKeyHash {
    std::size_t operator()(const AccountSymbolSideKey& key) const noexcept {
      const std::size_t h1 = std::hash<trading::AccountId>{}(key.account_id);
      const std::size_t h2 = std::hash<trading::SymbolId>{}(key.symbol_id);
      const std::size_t h3 =
          std::hash<std::uint8_t>{}(static_cast<std::uint8_t>(key.side));
      constexpr std::size_t kMix =
          static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
      std::size_t combined = h1 ^ (h2 + kMix + (h1 << 6) + (h1 >> 2));
      return combined ^ (h3 + kMix + (combined << 6) + (combined >> 2));
    }
  };

  struct AccountState {
    std::deque<CancelLeg> recent_cancels;
    std::deque<std::uint64_t> fill_ts_ns;
    std::uint64_t fill_watermark_ts_ns{0};
    std::uint64_t cancel_watermark_ts_ns{0};

    void Reset() noexcept {
      recent_cancels.clear();
      fill_ts_ns.clear();
      fill_watermark_ts_ns = 0;
      cancel_watermark_ts_ns = 0;
    }
  };

  void HandleBookTop(const SurveillanceEvent& event);
  void HandleOrderNew(const SurveillanceEvent& event);
  void HandleTrade(const SurveillanceEvent& event);
  void HandleOrderCancel(const SurveillanceEvent& event);
  void HandleOrderReject(const SurveillanceEvent& event);

  AccountState& GetOrCreateAccountState(const AccountSymbolSideKey& key);
  void RecordFill(trading::AccountId account_id, trading::SymbolId symbol_id,
                  trading::Side side, std::uint64_t ts_ns);
  bool HasRecentOppositeFill(trading::AccountId account_id,
                             trading::SymbolId symbol_id,
                             trading::Side layering_side,
                             std::uint64_t earliest_submit_ts_ns,
                             std::uint64_t cancel_ts_ns) const;
  bool HasFavorableTopMove(trading::SymbolId symbol_id,
                           trading::Side layering_side,
                           const CancelLeg* snapshot_ref) const;
  static void InsertCancelLegBounded(std::deque<CancelLeg>& legs,
                                     const CancelLeg& leg,
                                     std::size_t max_cancels);
  static std::uint64_t SaturatingAdd(std::uint64_t a, std::uint64_t b) noexcept;
  void EmitAlert(trading::AccountId account_id, trading::SymbolId symbol_id,
                 trading::Side side, std::uint64_t cancel_ts_ns,
                 std::size_t distinct_levels, std::uint64_t total_qty,
                 std::uint64_t evidence_seq_start,
                 std::uint64_t evidence_seq_end);

  LayeringConfig config_;
  ISurveillanceSink* sink_{nullptr};
  BoundedLruMap<trading::OrderId, TrackedOrder> orders_;
  BoundedLruMap<AccountSymbolSideKey, AccountState, AccountSymbolSideKeyHash>
      accounts_;
  BoundedLruMap<trading::SymbolId, SymbolBookState> symbols_;
  std::uint64_t alert_count_{0};
  std::uint64_t next_alert_id_{0};
};

}  // namespace surveillance
