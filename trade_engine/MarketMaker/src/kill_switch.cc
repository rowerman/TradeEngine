#include "mm/kill_switch.h"

#include <cmath>
#include <limits>

namespace mm {

KillSwitchGuard::KillSwitchGuard(KillSwitchConfig config) noexcept
    : config_(config) {}

bool KillSwitchGuard::Trip(KillSwitchReason reason,
                           std::uint64_t now_ns) noexcept {
  if (!tripped_) {
    tripped_ = true;
    reason_ = reason;
    tripped_at_ns_ = now_ns;
  }
  return tripped_;
}

void KillSwitchGuard::ClearTripState() noexcept {
  tripped_ = false;
  reason_ = KillSwitchReason::kNone;
  tripped_at_ns_ = 0;
}

void KillSwitchGuard::MaybeAutoReset(KillSwitchReason domain) noexcept {
  if (config_.require_manual_reset || !tripped_ || reason_ != domain) {
    return;
  }
  if (domain != KillSwitchReason::kConsecutiveRejects &&
      config_.max_consecutive_rejects > 0 &&
      consecutive_rejects_ >= config_.max_consecutive_rejects) {
    // Preserve the latch and its timestamp, but re-attribute the trip to the
    // still-active rejection streak instead of clearing it.
    reason_ = KillSwitchReason::kConsecutiveRejects;
    return;
  }
  ClearTripState();
}

bool KillSwitchGuard::OnPnlUpdate(double net_pnl,
                                  std::uint64_t now_ns) noexcept {
  if (std::isfinite(config_.max_loss) && config_.max_loss > 0.0) {
    if (!std::isfinite(net_pnl) || net_pnl <= -config_.max_loss) {
      return Trip(KillSwitchReason::kMaxLoss, now_ns);
    }
    MaybeAutoReset(KillSwitchReason::kMaxLoss);
  }
  return tripped_;
}

bool KillSwitchGuard::OnFeedCheck(std::uint64_t last_feed_ns,
                                  std::uint64_t now_ns) noexcept {
  if (config_.max_feed_stale_ns > 0) {
    const bool stale =
        last_feed_ns == 0 ||
        (now_ns > last_feed_ns &&
         now_ns - last_feed_ns > config_.max_feed_stale_ns);
    if (stale) {
      return Trip(KillSwitchReason::kFeedStale, now_ns);
    }
    MaybeAutoReset(KillSwitchReason::kFeedStale);
  }
  return tripped_;
}

bool KillSwitchGuard::OnBookState(bool synced, bool crossed,
                                  std::uint64_t now_ns) noexcept {
  const bool abnormal = (config_.trip_on_unsynced_book && !synced) ||
                        (config_.trip_on_crossed_book && crossed);
  if (abnormal) {
    return Trip(KillSwitchReason::kBookAbnormal, now_ns);
  }
  MaybeAutoReset(KillSwitchReason::kBookAbnormal);
  return tripped_;
}

bool KillSwitchGuard::OnOrderReject(std::uint64_t now_ns) noexcept {
  if (consecutive_rejects_ < std::numeric_limits<std::uint32_t>::max()) {
    ++consecutive_rejects_;
  }
  if (config_.max_consecutive_rejects > 0 &&
      consecutive_rejects_ >= config_.max_consecutive_rejects) {
    return Trip(KillSwitchReason::kConsecutiveRejects, now_ns);
  }
  return tripped_;
}

void KillSwitchGuard::OnOrderAccepted() noexcept {
  consecutive_rejects_ = 0;
  MaybeAutoReset(KillSwitchReason::kConsecutiveRejects);
}

bool KillSwitchGuard::TripManual(std::uint64_t now_ns) noexcept {
  return Trip(KillSwitchReason::kManual, now_ns);
}

void KillSwitchGuard::ManualReset() noexcept {
  ClearTripState();
  consecutive_rejects_ = 0;
}

KillSwitchStatus KillSwitchGuard::status() const noexcept {
  return KillSwitchStatus{
      .tripped = tripped_,
      .reason = reason_,
      .tripped_at_ns = tripped_at_ns_,
      .consecutive_rejects = consecutive_rejects_,
  };
}

ThrottleDecision KillSwitchGuard::EvaluateCancel(
    CancelRateThrottler& throttler, std::uint64_t now_ns) const {
  return throttler.CheckCancel(now_ns, CancelPriority::kKillSwitch);
}

QuoteUpdateResult KillSwitchGuard::EnforceOnQuoteManager(
    QuoteManager& qm, CancelRateThrottler* throttler,
    std::uint64_t now_ns) const {
  if (!tripped_) {
    return QuoteUpdateResult{};
  }
  // Kill-switch cancels use kKillSwitch and are never blocked, so no
  // CheckCancel() call is needed. Emitted cancels are recorded so Post-reset
  // PretradeRisk cancel-ratio accounting stays accurate.
  const QuoteUpdateResult result = qm.CancelAll(now_ns);
  if (throttler != nullptr) {
    if (result.sent_bid_cancel) {
      throttler->RecordCancel(now_ns);
    }
    if (result.sent_ask_cancel) {
      throttler->RecordCancel(now_ns);
    }
  }
  return result;
}

}  // namespace mm
