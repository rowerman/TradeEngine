#pragma once

#include <cstdint>

#include "mm/cancel_throttler.h"
#include "mm/quote_manager.h"

namespace mm {

enum class KillSwitchReason : std::uint8_t {
  kNone = 0,
  kMaxLoss,
  kFeedStale,
  kBookAbnormal,
  kConsecutiveRejects,
  kManual,
};

struct KillSwitchConfig {
  // Positive loss threshold; trips when net_pnl <= -max_loss or net_pnl is
  // non-finite. Values <= 0 (or non-finite) disable the loss check entirely.
  double max_loss{10000.0};
  // 0 disables the feed-staleness check.
  std::uint64_t max_feed_stale_ns{1'000'000'000ULL};
  // 0 disables the consecutive-reject check.
  std::uint32_t max_consecutive_rejects{5};
  bool trip_on_crossed_book{true};
  // Callers should only invoke OnBookState() after initial book sync unless
  // they want an unsynced book (e.g. startup or sequence gap) to trip.
  bool trip_on_unsynced_book{true};
  // When true the guard is latched: only ManualReset() clears the trip.
  // When false, a passing check of the same anomaly class auto-clears it.
  bool require_manual_reset{true};
};

struct KillSwitchStatus {
  bool tripped{false};
  KillSwitchReason reason{KillSwitchReason::kNone};
  std::uint64_t tripped_at_ns{0};
  // Live rejection streak since the last OnOrderAccepted() or ManualReset().
  std::uint32_t consecutive_rejects{0};
};

// Single-threaded, allocation-free market-making kill switch.
//
// Trip semantics:
// - First tripping anomaly latches reason and tripped_at_ns; later anomalies
//   never overwrite them while tripped.
// - All On* methods except OnOrderAccepted() return is_tripped();
//   OnOrderAccepted() returns void.
// - With require_manual_reset == true nothing clears tripped except
//   ManualReset(). With require_manual_reset == false, a clean check in the
//   same anomaly domain clears a trip owned by that domain, unless the live
//   consecutive_rejects streak is at/above a positive max_consecutive_rejects,
//   in which case the trip transitions to kConsecutiveRejects instead of
//   clearing; kManual still requires ManualReset().
class KillSwitchGuard {
 public:
  explicit KillSwitchGuard(KillSwitchConfig config = {}) noexcept;

  bool OnPnlUpdate(double net_pnl, std::uint64_t now_ns) noexcept;

  bool OnFeedCheck(std::uint64_t last_feed_ns, std::uint64_t now_ns) noexcept;

  bool OnBookState(bool synced, bool crossed, std::uint64_t now_ns) noexcept;

  bool OnOrderReject(std::uint64_t now_ns) noexcept;

  void OnOrderAccepted() noexcept;

  bool TripManual(std::uint64_t now_ns) noexcept;

  void ManualReset() noexcept;

  [[nodiscard]] bool is_tripped() const noexcept { return tripped_; }
  [[nodiscard]] KillSwitchReason reason() const noexcept { return reason_; }
  [[nodiscard]] std::uint64_t tripped_at_ns() const noexcept {
    return tripped_at_ns_;
  }
  [[nodiscard]] std::uint32_t consecutive_rejects() const noexcept {
    return consecutive_rejects_;
  }
  [[nodiscard]] KillSwitchStatus status() const noexcept;
  [[nodiscard]] const KillSwitchConfig& config() const noexcept {
    return config_;
  }

  [[nodiscard]] CancelPriority cancel_priority() const noexcept {
    return CancelPriority::kKillSwitch;
  }

  // Always evaluated with CancelPriority::kKillSwitch, bypassing hysteresis,
  // cancel-ratio and rate-limit (max_cancels_per_window) blocks.
  [[nodiscard]] ThrottleDecision EvaluateCancel(
      CancelRateThrottler& throttler, std::uint64_t now_ns) const;

  // When tripped, calls QuoteManager::CancelAll(now_ns); if throttler is
  // non-null, each emitted cancel is recorded via RecordCancel(now_ns) after
  // emission (kill-switch cancels are never blocked). Returns an empty result
  // when not tripped. KillSwitchGuard does not intercept QuoteManager
  // directly: callers must gate QuoteManager::UpdateQuotes() on !is_tripped().
  [[nodiscard]] QuoteUpdateResult EnforceOnQuoteManager(
      QuoteManager& qm, CancelRateThrottler* throttler,
      std::uint64_t now_ns) const;

 private:
  bool Trip(KillSwitchReason reason, std::uint64_t now_ns) noexcept;
  void ClearTripState() noexcept;
  void MaybeAutoReset(KillSwitchReason domain) noexcept;

  KillSwitchConfig config_;
  bool tripped_{false};
  KillSwitchReason reason_{KillSwitchReason::kNone};
  std::uint64_t tripped_at_ns_{0};
  std::uint32_t consecutive_rejects_{0};
};

}  // namespace mm
