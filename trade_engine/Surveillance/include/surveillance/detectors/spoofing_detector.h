#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>

#include "surveillance/event_adapter.h"
#include "surveillance/event_time_window.h"
#include "surveillance/types.h"
#include "surveillance/window_state.h"

namespace surveillance {

struct SpoofingConfig {
  // A resting order is "large" when qty >= min_large_order_qty and, once a
  // top-of-book average is known, qty >= large_order_qty_multiplier * avg.
  double large_order_qty_multiplier{5.0};
  trading::Qty min_large_order_qty{1000};
  // Max event-time delta between an opposite-side fill by the same account and
  // the cancellation of the large resting order.
  std::uint64_t cancel_after_trade_window_ns{2'000'000'000ULL};
  // Rolling event-time window for repeated spoof episodes per (account, symbol).
  std::uint64_t repeat_window_ns{60'000'000'000ULL};
  // Qualified episodes required within repeat_window_ns before alerting.
  std::uint32_t min_repeat_count{2};
  // Buy spoof requires best bid to rise above the placement-time snapshot;
  // sell spoof requires best ask to fall below the snapshot.
  bool require_favorable_top_move{true};
  std::size_t max_tracked_orders{65536};
  std::size_t max_tracked_symbols{4096};
  std::size_t max_tracked_accounts{16384};
  std::size_t max_episodes_per_account_symbol{128};
};

// Deterministic, event-timestamp-driven spoofing detector.
//
// An episode qualifies when a tracked large resting order is cancelled while:
//   1. the same account has an opposite-side fill on the symbol within
//      cancel_after_trade_window_ns (fill at or after placement, at or before
//      cancel), and
//   2. when require_favorable_top_move is set, top-of-book moved favorably
//      relative to the placement-time snapshot.
// Qualified episodes are counted per (account, symbol) in a bounded
// EventTimeWindow; once min_repeat_count is reached an alert is emitted.
//
// No wall or monotonic clocks are consulted. Not thread-safe.
class SpoofingDetector {
 public:
  explicit SpoofingDetector(SpoofingConfig config = {},
                            ISurveillanceSink* sink = nullptr);

  void OnEvent(const SurveillanceEvent& event);
  void Reset();

  [[nodiscard]] std::size_t tracked_order_count() const noexcept;
  [[nodiscard]] std::size_t tracked_symbol_count() const noexcept;
  [[nodiscard]] std::size_t tracked_account_count() const noexcept;
  [[nodiscard]] std::uint64_t alert_count() const noexcept;
  [[nodiscard]] std::uint64_t episode_count() const noexcept;
  [[nodiscard]] const SpoofingConfig& config() const noexcept {
    return config_;
  }

 private:
  struct SymbolBookState {
    trading::Price best_bid{0};
    trading::Price best_ask{0};
    double avg_top_book_qty{0.0};
    bool has_bid{false};
    bool has_ask{false};
    bool has_avg_qty{false};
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

  struct AccountSymbolKey {
    trading::AccountId account_id{0};
    trading::SymbolId symbol_id{0};
    bool operator==(const AccountSymbolKey&) const = default;
  };

  struct AccountSymbolKeyHash {
    std::size_t operator()(const AccountSymbolKey& key) const noexcept {
      const std::size_t h1 =
          std::hash<trading::AccountId>{}(key.account_id);
      const std::size_t h2 = std::hash<trading::SymbolId>{}(key.symbol_id);
      constexpr std::size_t kMix =
          static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
      return h1 ^ (h2 + kMix + (h1 << 6) + (h1 >> 2));
    }
  };

  struct EpisodeEvidence {
    std::uint64_t ts_ns{0};
    trading::SeqNum start_seq{0};
  };

  struct AccountSymbolState {
    AccountSymbolState() = default;
    AccountSymbolState(std::uint64_t window_ns, std::size_t max_entries)
        : episodes(window_ns, max_entries) {}

    void Reset(std::uint64_t window_ns, std::size_t max_entries) noexcept {
      episodes.Reset(window_ns, max_entries);
      evidence.clear();
      last_buy_fill_ts_ns = 0;
      has_buy_fill = false;
      last_sell_fill_ts_ns = 0;
      has_sell_fill = false;
    }

    EventTimeWindow episodes;
    std::deque<EpisodeEvidence> evidence;
    std::uint64_t last_buy_fill_ts_ns{0};
    bool has_buy_fill{false};
    std::uint64_t last_sell_fill_ts_ns{0};
    bool has_sell_fill{false};
  };

  static constexpr double kBookQtyEwmaAlpha = 0.2;

  void ClearTaintedState();
  void HandleBookTop(const SurveillanceEvent& event);
  void HandleOrderNew(const SurveillanceEvent& event);
  void HandleTrade(const SurveillanceEvent& event);
  void HandleOrderCancel(const SurveillanceEvent& event);
  void HandleOrderReject(const SurveillanceEvent& event);

  AccountSymbolState& GetOrCreateAccountState(
      const AccountSymbolKey& key);
  void RecordFill(trading::AccountId account_id, trading::SymbolId symbol_id,
                  trading::Side side, std::uint64_t ts_ns);
  bool IsLargeOrder(trading::SymbolId symbol_id, trading::Qty qty) const;
  bool HasRecentOppositeFill(const AccountSymbolState& state,
                             trading::Side spoof_side,
                             std::uint64_t submit_ts_ns,
                             std::uint64_t cancel_ts_ns,
                             std::uint64_t* fill_ts_out) const;
  bool HasFavorableTopMove(const TrackedOrder& order) const;
  void EmitAlert(const TrackedOrder& order, std::uint64_t cancel_ts_ns,
                 trading::SeqNum cancel_seq_no,
                 std::uint64_t repeat_count, double avg_top_book_qty,
                 std::uint64_t cancel_after_fill_ns);

  SpoofingConfig config_;
  ISurveillanceSink* sink_{nullptr};
  BoundedLruMap<trading::OrderId, TrackedOrder> orders_;
  BoundedLruMap<trading::SymbolId, SymbolBookState> symbols_;
  BoundedLruMap<AccountSymbolKey, AccountSymbolState, AccountSymbolKeyHash>
      accounts_;
  std::uint64_t alert_count_{0};
  std::uint64_t episode_count_{0};
  std::uint64_t next_alert_id_{0};
};

}  // namespace surveillance
