#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <unordered_map>

#include "surveillance/event_adapter.h"
#include "surveillance/event_time_window.h"
#include "surveillance/types.h"
#include "surveillance/window_state.h"

namespace surveillance {

struct WashTradeConfig {
  // Rolling event-time window for self trades, mutual pair trades and symbol
  // volume.
  std::uint64_t window_ns{60'000'000'000ULL};
  // Minimum self trades within the window before alerting.
  std::uint32_t min_self_trades{1};
  // Minimum total mutual trades between an unordered account pair within the
  // window.
  std::uint32_t min_mutual_trades{4};
  // Minimum total matched quantity between an unordered account pair within
  // the window.
  trading::Qty min_mutual_qty{100};
  // min(a_to_b_qty, b_to_a_qty) / (a_to_b_qty + b_to_a_qty) must be >= this.
  double min_bidirectionality_ratio{0.25};
  // Optional minimum share of the symbol's rolling volume:
  // pair_qty / symbol_qty >= min_volume_share. Disabled when <= 0.
  double min_volume_share{0.0};
  // When true, only flag non-self pairs belonging to the same beneficial owner
  // group. When false, flag unrelated bidirectional pairs too (related pairs
  // get higher severity and score).
  bool require_related_group_for_pair{false};
  // Global LRU hard cap for unordered account-pair (per symbol) states.
  std::size_t max_account_pairs{65536};
  // Global LRU hard cap for rolling symbol volume states.
  std::size_t max_symbols{4096};
  // Per-window event cap to prevent unbounded per-key memory.
  std::size_t max_events_per_window{128};
  // Per-window event cap for symbol volume tracking. Kept separate from
  // max_events_per_window so liquid symbols do not undercount rolling volume.
  std::size_t max_symbol_events_per_window{4096};
};

// Deterministic, event-timestamp-driven wash-trade detector.
//
// Detects:
//   1. Self trades (aggressor == counterparty == nonzero account).
//   2. Cyclic bidirectionality between an unordered canonical account pair
//      {min(a, b), max(a, b)} on a symbol, optionally requiring accounts to
//      share a beneficial-owner group.
//
// Directional quantities are tracked in separate bounded EventTimeWindows so
// expired trades roll out of both sums instead of drifting cumulatively.
//
// No wall or monotonic clocks are consulted. Not thread-safe.
class WashTradeDetector {
 public:
  using GroupId = std::uint64_t;

  explicit WashTradeDetector(WashTradeConfig config = {},
                             ISurveillanceSink* sink = nullptr);

  void OnEvent(const SurveillanceEvent& event);

  // Assigns an account to a beneficial-owner group. group_id == 0 clears the
  // mapping; account_id == 0 is ignored.
  void SetAccountGroup(trading::AccountId account_id, GroupId group_id);
  void ClearAccountGroups();

  // True when both accounts are nonzero and either equal or mapped to the same
  // nonzero beneficial-owner group.
  [[nodiscard]] bool AreRelatedAccounts(trading::AccountId a,
                                        trading::AccountId b) const noexcept;

  // Full reset: clears rolling state, alert counters and group mappings.
  void Reset();

  // Clears rolling window state after a data gap while preserving alert
  // counters (alert_count_, next_alert_id_) and group mappings.
  void ClearTaintedState();

  [[nodiscard]] std::size_t pair_count() const noexcept;
  [[nodiscard]] std::size_t symbol_count() const noexcept;
  [[nodiscard]] std::uint64_t alert_count() const noexcept;
  [[nodiscard]] const WashTradeConfig& config() const noexcept {
    return config_;
  }

 private:
  struct TradeEvidence {
    std::uint64_t ts_ns{0};
    trading::SeqNum seq_no{0};
  };

  struct PairState {
    PairState() = default;
    PairState(std::uint64_t window_ns, std::size_t max_events)
        : a_to_b(window_ns, max_events),
          b_to_a(window_ns, max_events),
          self(window_ns, max_events) {}

    void Reset(std::uint64_t window_ns, std::size_t max_events) noexcept {
      a_to_b.Reset(window_ns, max_events);
      b_to_a.Reset(window_ns, max_events);
      self.Reset(window_ns, max_events);
      a_to_b_evidence.clear();
      b_to_a_evidence.clear();
      self_evidence.clear();
    }

    // Directional windows relative to canonical pair {min(a,b), max(a,b)}.
    EventTimeWindow a_to_b;
    EventTimeWindow b_to_a;
    EventTimeWindow self;
    std::deque<TradeEvidence> a_to_b_evidence;
    std::deque<TradeEvidence> b_to_a_evidence;
    std::deque<TradeEvidence> self_evidence;
  };

  struct SymbolVolumeState {
    SymbolVolumeState() = default;
    SymbolVolumeState(std::uint64_t window_ns, std::size_t max_events)
        : trades(window_ns, max_events) {}

    void Reset(std::uint64_t window_ns, std::size_t max_events) noexcept {
      trades.Reset(window_ns, max_events);
    }

    EventTimeWindow trades;
  };

  struct PairSymbolKey {
    AccountPairKey pair;
    trading::SymbolId symbol_id{0};
    bool operator==(const PairSymbolKey&) const = default;
  };

  struct PairSymbolKeyHash {
    std::size_t operator()(const PairSymbolKey& key) const noexcept {
      const std::size_t h1 = AccountPairKeyHash{}(key.pair);
      const std::size_t h2 = std::hash<trading::SymbolId>{}(key.symbol_id);
      constexpr std::size_t kMix =
          static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
      return h1 ^ (h2 + kMix + (h1 << 6) + (h1 >> 2));
    }
  };

  void HandleTrade(const SurveillanceEvent& event);
  void HandleSelfTrade(const SurveillanceEvent& event);
  void HandlePairTrade(const SurveillanceEvent& event);

  PairState& GetOrCreatePairState(const PairSymbolKey& key);
  SymbolVolumeState& GetOrCreateSymbolState(trading::SymbolId symbol_id);
  void RecordSymbolVolume(const SurveillanceEvent& event);
  [[nodiscard]] std::uint64_t SymbolVolume(
      trading::SymbolId symbol_id) const;

  static void InsertEvidence(std::deque<TradeEvidence>& evidence,
                             std::uint64_t ts_ns,
                             trading::SeqNum seq_no);
  static void TrimEvidence(std::deque<TradeEvidence>& evidence,
                           const EventTimeWindow& window);
  static bool RecordTrade(EventTimeWindow& window,
                          std::deque<TradeEvidence>& evidence,
                          std::uint64_t ts_ns, std::uint64_t qty,
                          trading::SeqNum seq_no, std::size_t max_events);
  static void AccumulateSeqRange(const std::deque<TradeEvidence>& evidence,
                                 std::uint64_t* start_out,
                                 std::uint64_t* end_out);
  static std::uint64_t SaturatingAdd(std::uint64_t a,
                                     std::uint64_t b) noexcept;

  void EmitSelfAlert(const SurveillanceEvent& event, const PairState& state,
                     std::uint64_t self_count);
  void EmitPairAlert(const SurveillanceEvent& event, trading::AccountId lo,
                     trading::AccountId hi, const PairState& state,
                     std::uint64_t total_qty, std::uint64_t total_trades,
                     double bidir_ratio, bool related);

  WashTradeConfig config_;
  ISurveillanceSink* sink_{nullptr};
  BoundedLruMap<PairSymbolKey, PairState, PairSymbolKeyHash> pairs_;
  BoundedLruMap<trading::SymbolId, SymbolVolumeState> symbols_;
  std::unordered_map<trading::AccountId, GroupId> account_groups_;
  std::uint64_t alert_count_{0};
  std::uint64_t next_alert_id_{0};
};

}  // namespace surveillance
