#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>

#include "surveillance/event_adapter.h"
#include "surveillance/types.h"
#include "surveillance/window_state.h"

namespace surveillance {

struct CancelRatioConfig {
  // Rolling event-time window (10s) for orders/cancels.
  std::uint64_t window_ns{10'000'000'000ULL};
  // Minimum kOrderNew events in window_ns before evaluating alerts.
  std::uint32_t min_samples{20};
  // cancel_count / order_count >= threshold.
  double max_cancel_ratio{0.85};
  // Minimum kOrderNew events in burst_window_ns to flag an order burst.
  std::uint64_t min_order_burst_rate{50};
  // Rolling window for high-frequency order bursts.
  std::uint64_t burst_window_ns{1'000'000'000ULL};
  // Nanosecond threshold for a flash cancel (lifetime < threshold).
  std::uint64_t flash_cancel_lifetime_ns{10'000'000ULL};
  // flash_cancel_count / cancel_count >= threshold.
  double min_flash_cancel_ratio{0.5};
  // Global LRU hard cap for per-(account_id, symbol_id) state.
  std::size_t max_accounts{16384};
  // Global LRU hard cap for order_id -> submit metadata.
  std::size_t max_orders{131072};
  // Bounded per-window entry cap.
  std::size_t max_events_per_window{256};
};

// Deterministic, event-timestamp-driven cancel-ratio detector.
//
// Tracks rolling per-(account, symbol) order and cancel counts using
// EventTimeWindow, full nanosecond order lifetimes, and bounded global LRU
// tables. A cancel-ratio alert is evaluated only once at least min_samples
// orders are live in the window, preventing false positives from new accounts.
// Flash-cancel alerts use nanosecond lifetime precision and require a
// non-overlapping safe timestamp difference. High-frequency order bursts are
// tracked independently in a shorter rolling window. No wall or monotonic
// clocks are consulted. Not thread-safe.
class CancelRatioDetector {
 public:
  explicit CancelRatioDetector(CancelRatioConfig config = {},
                               ISurveillanceSink* sink = nullptr);

  void OnEvent(const SurveillanceEvent& event);

  // Full reset: clears tracked state, alert counters and next alert id.
  void Reset();

  // Clears tainted state after a data gap while preserving alert_count_ and
  // next_alert_id_ monotonically.
  void ClearTaintedState();

  [[nodiscard]] std::size_t tracked_account_count() const noexcept;
  [[nodiscard]] std::size_t tracked_order_count() const noexcept;
  [[nodiscard]] std::uint64_t alert_count() const noexcept;
  [[nodiscard]] const CancelRatioConfig& config() const noexcept {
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

  struct OrderSubmitMeta {
    std::uint64_t submit_ts_ns{0};
    trading::AccountId account_id{0};
    trading::SymbolId symbol_id{0};
    trading::SeqNum seq_no{0};
  };

  struct SeqEntry {
    std::uint64_t ts_ns{0};
    trading::SeqNum seq_no{0};
  };

  struct AccountState {
    EventTimeWindow order_events;
    EventTimeWindow cancel_events;
    EventTimeWindow flash_cancel_events;
    EventTimeWindow burst_events;
    std::deque<SeqEntry> order_seqs;
    std::uint64_t min_lifetime_ns{0};
    std::uint64_t last_lifetime_ns{0};
    std::uint64_t last_ts_ns{0};
    bool has_lifetime_ns{false};

    void Reset(std::uint64_t window_ns, std::uint64_t burst_window_ns,
               std::size_t max_events) noexcept {
      order_events.Reset(window_ns, max_events);
      cancel_events.Reset(window_ns, max_events);
      flash_cancel_events.Reset(window_ns, max_events);
      burst_events.Reset(burst_window_ns, max_events);
      order_seqs.clear();
      min_lifetime_ns = 0;
      last_lifetime_ns = 0;
      last_ts_ns = 0;
      has_lifetime_ns = false;
    }
  };

  void HandleOrderNew(const SurveillanceEvent& event);
  void HandleOrderCancel(const SurveillanceEvent& event);
  void HandleOrderReject(const SurveillanceEvent& event);

  AccountState& GetOrCreateAccountState(const AccountSymbolKey& key);
  void SyncWindows(AccountState& state, std::uint64_t ts_ns);
  void PushOrderEvent(AccountState& state, const SurveillanceEvent& event);
  void MirrorSeqPush(std::deque<SeqEntry>& seqs, std::uint64_t ts_ns,
                     trading::SeqNum seq_no,
                     std::uint64_t watermark_ts_ns) const;
  static void PruneSeqWindow(std::deque<SeqEntry>& seqs,
                             std::uint64_t watermark_ts_ns,
                             std::uint64_t window_ns);
  static void SeqRangeForEvidence(const AccountState& state,
                                  const SurveillanceEvent& event,
                                  std::uint64_t& start_seq,
                                  std::uint64_t& end_seq);

  void EmitCancelAlert(trading::AccountId account_id,
                       trading::SymbolId symbol_id, std::size_t order_count,
                       std::size_t cancel_count, std::size_t flash_count,
                       double cancel_ratio, double flash_ratio,
                       std::uint64_t min_lifetime_ns,
                       std::uint64_t last_lifetime_ns,
                       const SurveillanceEvent& event,
                       std::uint64_t evidence_start,
                       std::uint64_t evidence_end);
  void EmitBurstAlert(const SurveillanceEvent& event, std::size_t order_count,
                      std::size_t burst_count, std::uint64_t evidence_start,
                      std::uint64_t evidence_end);
  void PublishAlert(AlertEvent& alert);

  CancelRatioConfig config_;
  ISurveillanceSink* sink_{nullptr};
  BoundedLruMap<AccountSymbolKey, AccountState, AccountSymbolKeyHash>
      accounts_;
  BoundedLruMap<trading::OrderId, OrderSubmitMeta> orders_;
  std::uint64_t alert_count_{0};
  std::uint64_t next_alert_id_{0};
};

}  // namespace surveillance
