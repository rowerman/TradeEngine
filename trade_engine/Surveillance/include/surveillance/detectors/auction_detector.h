#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <unordered_map>

#include "surveillance/event_adapter.h"
#include "surveillance/types.h"
#include "surveillance/window_state.h"

namespace surveillance {

struct AuctionConfig {
  // Trailing window of the auction phase considered "late" for linking a large
  // cancel to a subsequent reference price update.
  std::uint64_t late_cancel_window_ns{60'000'000'000ULL};
  // Minimum reference price swing in bps caused by a late large cancel.
  double min_ref_price_drop_bps{150.0};
  // Minimum qty for a large auction inducing order (limit-up/down bait).
  trading::Qty min_inducing_order_qty{1000};
  // Reserved for future limit-inducing-order filtering: band from
  // reference/previous close identifying limit inducing orders.
  double limit_price_band_bps{950.0};
  // Enable built-in indicative clearing price estimator when no external
  // reference price has been injected for the current auction phase.
  bool use_estimated_ref_price_fallback{true};
  // Global LRU hard cap for per-symbol auction state.
  std::size_t max_symbols{4096};
  // Bounded resting auction orders per symbol.
  std::size_t max_orders_per_symbol{2048};
  // Global LRU hard cap for order_id -> AuctionOrder.
  std::size_t max_orders{131072};
};

// Deterministic, event-timestamp-driven auction manipulation detector.
//
// Operates only during opening/closing auction phases and tracks a per-symbol
// resting auction order book. Supports two reference price sources: an
// externally injected reference price (kReferencePrice event or
// SetReferencePrice helper) and a built-in max-matched-volume indicative
// clearing price estimator over tracked resting orders. A late large cancel
// that causes a reference price dive/jump (directly through the estimator or
// via a subsequent external reference price update within the late window)
// emits RuleKind::kAuctionManipulation. No wall or monotonic clocks are
// consulted. Not thread-safe.
class AuctionDetector {
 public:
  explicit AuctionDetector(AuctionConfig config = {},
                           ISurveillanceSink* sink = nullptr);

  void OnEvent(const SurveillanceEvent& event);

  // Injects an external reference price for a symbol at the given event time.
  void SetReferencePrice(trading::SymbolId symbol_id, trading::Price ref_price,
                         std::uint64_t ts_ns, trading::SeqNum seq_no = 0);

  // Full reset: clears tracked state, alert counters and next alert id.
  void Reset();

  // Clears tainted state after a data gap while preserving alert_count_ and
  // next_alert_id_ monotonically.
  void ClearTaintedState();

  [[nodiscard]] std::size_t tracked_symbol_count() const noexcept;
  [[nodiscard]] std::size_t tracked_order_count() const noexcept;
  [[nodiscard]] std::uint64_t alert_count() const noexcept;
  [[nodiscard]] const AuctionConfig& config() const noexcept {
    return config_;
  }

 private:
  struct AuctionOrder {
    trading::OrderId order_id{0};
    trading::AccountId account_id{0};
    trading::SymbolId symbol_id{0};
    trading::Side side{trading::Side::kBuy};
    trading::Price price{0};
    trading::Qty qty{0};
    std::uint64_t submit_ts_ns{0};
    trading::SeqNum seq_no{0};
  };

  struct PendingCancel {
    trading::AccountId account_id{0};
    trading::Qty qty{0};
    trading::Side side{trading::Side::kBuy};
    std::uint64_t ts_ns{0};
    trading::SeqNum seq_no{0};
    trading::Price before_ref{0};
    trading::SeqNum cancel_seq_no{0};
  };

  struct SymbolAuctionState {
    trading::SessionPhase phase{trading::SessionPhase::kContinuous};
    bool has_phase{false};
    bool has_external_ref{false};
    trading::Price external_ref_price{0};
    trading::Price prev_ref_price{0};
    trading::Price current_ref_price{0};
    trading::Price baseline_ref_price{0};
    std::uint64_t last_ts_ns{0};
    bool has_pending_cancel{false};
    PendingCancel pending{};
    std::list<AuctionOrder> book_list;
    std::unordered_map<trading::OrderId, std::list<AuctionOrder>::iterator>
        book;

    void Reset() noexcept {
      phase = trading::SessionPhase::kContinuous;
      has_phase = false;
      has_external_ref = false;
      external_ref_price = 0;
      prev_ref_price = 0;
      current_ref_price = 0;
      baseline_ref_price = 0;
      last_ts_ns = 0;
      has_pending_cancel = false;
      pending = PendingCancel{};
      book.clear();
      book_list.clear();
    }
  };

  static bool IsAuctionPhase(trading::SessionPhase phase) noexcept;

  SymbolAuctionState& GetOrCreateSymbolState(trading::SymbolId symbol_id);
  void SyncPhase(SymbolAuctionState& state, trading::SessionPhase new_phase,
                 std::uint64_t ts_ns);
  void ClearBook(SymbolAuctionState& state);
  void EraseBookEntry(SymbolAuctionState& state, trading::OrderId order_id);
  void RemoveOrderFromSymbolBook(trading::SymbolId symbol_id,
                                 trading::OrderId order_id);

  void HandleOrderNew(const SurveillanceEvent& event);
  void HandleOrderCancel(const SurveillanceEvent& event);
  void HandleOrderReject(const SurveillanceEvent& event);
  void HandleSessionPhaseChange(const SurveillanceEvent& event);
  void HandleReferenceUpdate(trading::SymbolId symbol_id,
                             trading::Price ref_price, std::uint64_t ts_ns,
                             trading::SeqNum seq_no);

  trading::Price EffectiveRefPrice(const SymbolAuctionState& state) const;
  trading::Price EstimateIndicativePrice(
      const SymbolAuctionState& state) const;

  void EmitAlert(trading::AccountId account_id, trading::SymbolId symbol_id,
                 std::uint64_t ts_ns, std::uint64_t evidence_start,
                 std::uint64_t evidence_end, double move_bps,
                 trading::Side side, trading::Qty qty,
                 trading::Price before_ref, trading::Price after_ref,
                 bool from_ref_update);
  void PublishAlert(AlertEvent& alert);

  AuctionConfig config_;
  ISurveillanceSink* sink_{nullptr};
  BoundedLruMap<trading::SymbolId, SymbolAuctionState> symbols_;
  BoundedLruMap<trading::OrderId, AuctionOrder> orders_;
  bool has_global_phase_{false};
  trading::SessionPhase global_phase_{trading::SessionPhase::kContinuous};
  std::uint64_t alert_count_{0};
  std::uint64_t next_alert_id_{0};
};

}  // namespace surveillance
