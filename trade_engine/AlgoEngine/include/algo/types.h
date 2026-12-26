#pragma once

#include <cstdint>
#include <optional>

#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace algo {

// Reused primitive types and constants from trading_common.
using trading::AccountId;
using trading::OrderId;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;
using trading::TradeId;
using trading::kPriceScale;
using trading::kPriceTick;

using ParentOrderId = std::uint64_t;
using ChildOrderId = std::uint64_t;

// Milliseconds. Two interpretations distinguished by context:
//   - Calendar helpers use exchange wall-clock time-of-day (ms since
//     midnight).
//   - IClock::NowMs() uses monotonic ms (for timers / elapsed durations),
//     independent of wall clock.
// Field names indicate which interpretation applies.
using TimestampMs = std::int64_t;

enum class AlgoType : std::uint8_t {
  kTwap,
  kVwap,
  kPov,
  kIceberg,
  kSniperSweep,
};

enum class ParentState : std::uint8_t {
  kPending,
  kActive,
  kPaused,
  kCancelling,
  kCompleted,             // filled_qty == total_qty
  kCompletedWithResidue,  // legitimate residue (odd lot / price limit) terminal
  kCancelled,
  kRejected,
};

enum class ChildState : std::uint8_t {
  kPendingNew,
  kLive,
  kPendingCancel,
  kFilled,
  kCancelled,
  kRejected,
};

// Mirrors gateway protocol semantics: there is no cum_qty, no partial-fill
// ExecType, and cancel rejects arrive as a distinct report kind.
enum class ReportKind : std::uint8_t {
  kAck,
  kFill,          // dedup by (child_id, trade_id), cross-check exec_qty/leaves_qty
  kCanceled,
  kNewReject,
  kCancelReject,  // revert to kLive if leaves > 0, keep kFilled if fully filled;
                  // must never return leaves to remaining_qty directly.
};

struct ChildOrderRequest {
  ParentOrderId parent_id{};
  ChildOrderId child_id{};
  SymbolId symbol_id{};
  AccountId account_id{};
  Side side{Side::kBuy};
  OrderType order_type{OrderType::kLimit};
  Price price{};
  Qty qty{};  // Must be > 0.
  TimestampMs submit_ts_ms{};
};

struct CancelChildRequest {
  ParentOrderId parent_id{};
  ChildOrderId child_id{};
  OrderId exchange_order_id{};  // 0 if not yet assigned (pending-new).
  SymbolId symbol_id{};
  TimestampMs request_ts_ms{};
};

struct ExecutionReport {
  ChildOrderId child_id{};
  OrderId exchange_order_id{};
  TradeId trade_id{};  // Must be non-zero for kFill; 0 otherwise.
  ReportKind kind{ReportKind::kAck};
  Price exec_price{};
  Qty exec_qty{};
  Qty leaves_qty{};
  TimestampMs report_ts_ms{};
  // May hold static_cast<std::uint32_t>(trading::RejectReason) or a
  // transport-specific code for rejects.
  std::uint32_t reject_reason{};
};

// Recovery / reconciliation contract frozen in Phase 0 and consumed in Phase 4.
struct ChildOrderSnapshot {
  ParentOrderId parent_id{};
  ChildOrderId child_id{};
  OrderId exchange_order_id{};
  SymbolId symbol_id{};
  Side side{Side::kBuy};
  OrderType order_type{OrderType::kLimit};
  Price price{};
  Qty orig_qty{};
  Qty filled_qty{};
  // leaves_qty == 0 in kCancelled/kRejected. orig_qty == filled_qty +
  // leaves_qty holds in active/filled states. trade_id dedup state for late
  // fills after recovery is managed separately from this snapshot.
  Qty leaves_qty{};
  ChildState state{ChildState::kPendingNew};
  bool cancel_pending_ack{false};
  TimestampMs last_update_ts_ms{};
};

struct MarketSnapshot {
  Price best_bid{};
  Price best_ask{};
  Qty bid_qty{};
  Qty ask_qty{};
  Price limit_up_price{};    // <= 0 means unknown / no bound.
  Price limit_down_price{};  // <= 0 means unknown / no bound.
  Price reference_price{};   // Prev close / arrival fallback price.
  Qty cum_market_volume{};   // Cumulative market volume of the session.
  // Cumulative OTHER participants' volume, explicitly excluding self-trades,
  // so POV target calculation cannot feed back on its own fills.
  Qty cum_other_volume{};
  bool valid{false};
};

// ---------------------------------------------------------------------------
// A-share continuous trading session calendar (wall clock ms since midnight).
//
//   Morning session:   [09:30:00.000, 11:30:00.000)  -> 7,200,000 ms
//   Lunch break:       [11:30:00.000, 13:00:00.000)  -> skipped
//   Afternoon session: [13:00:00.000, 15:00:00.000)  -> 7,200,000 ms
//   Total continuous:  14,400,000 ms (4 hours)
// ---------------------------------------------------------------------------
inline constexpr TimestampMs kMorningOpenMs = (9 * 60 + 30) * 60 * 1000LL;
inline constexpr TimestampMs kMorningCloseMs = (11 * 60 + 30) * 60 * 1000LL;
inline constexpr TimestampMs kAfternoonOpenMs = 13 * 60 * 60 * 1000LL;
inline constexpr TimestampMs kAfternoonCloseMs = 15 * 60 * 60 * 1000LL;
inline constexpr TimestampMs kMorningDurationMs =
    kMorningCloseMs - kMorningOpenMs;
inline constexpr TimestampMs kAfternoonDurationMs =
    kAfternoonCloseMs - kAfternoonOpenMs;
inline constexpr TimestampMs kTotalTradingDurationMs =
    kMorningDurationMs + kAfternoonDurationMs;

static_assert(kMorningDurationMs == 7'200'000);
static_assert(kAfternoonDurationMs == 7'200'000);
static_assert(kTotalTradingDurationMs == 14'400'000);

// True iff wall_ms_of_day is inside a continuous trading session:
// [09:30, 11:30) or [13:00, 15:00). Lunch break and endpoints are excluded.
inline constexpr bool IsInContinuousTrading(
    TimestampMs wall_ms_of_day) noexcept {
  return (wall_ms_of_day >= kMorningOpenMs &&
          wall_ms_of_day < kMorningCloseMs) ||
         (wall_ms_of_day >= kAfternoonOpenMs &&
          wall_ms_of_day < kAfternoonCloseMs);
}

// Maps a wall-clock timestamp to continuous-trading elapsed ms.
// Returns nullopt outside [09:30, 11:30) U [13:00, 15:00).
// For every valid t: ContinuousMsToWallMs(*WallMsToContinuousMs(t)) == t.
inline constexpr std::optional<TimestampMs> WallMsToContinuousMs(
    TimestampMs wall_ms_of_day) noexcept {
  if (wall_ms_of_day >= kMorningOpenMs && wall_ms_of_day < kMorningCloseMs) {
    return wall_ms_of_day - kMorningOpenMs;
  }
  if (wall_ms_of_day >= kAfternoonOpenMs &&
      wall_ms_of_day < kAfternoonCloseMs) {
    return kMorningDurationMs + (wall_ms_of_day - kAfternoonOpenMs);
  }
  return std::nullopt;
}

// Clamped mapping into [0, kTotalTradingDurationMs]:
//   before open        -> 0
//   lunch [11:30, 13:00] -> kMorningDurationMs (the lunch window collapses to
//                           the single boundary offset between sessions)
//   at/after close     -> kTotalTradingDurationMs
inline constexpr TimestampMs WallMsToContinuousMsClamped(
    TimestampMs wall_ms_of_day) noexcept {
  if (wall_ms_of_day <= kMorningOpenMs) {
    return 0;
  }
  if (wall_ms_of_day < kMorningCloseMs) {
    return wall_ms_of_day - kMorningOpenMs;
  }
  if (wall_ms_of_day <= kAfternoonOpenMs) {
    return kMorningDurationMs;
  }
  if (wall_ms_of_day < kAfternoonCloseMs) {
    return kMorningDurationMs + (wall_ms_of_day - kAfternoonOpenMs);
  }
  return kTotalTradingDurationMs;
}

// Maps continuous-trading elapsed ms back to wall clock.
// Accepts [0, kTotalTradingDurationMs] inclusive:
//   [0, kMorningDurationMs)                 -> [09:30, 11:30)
//   [kMorningDurationMs, kTotalTradingDurationMs) -> [13:00, 15:00)
//   kTotalTradingDurationMs (exact end)     -> 15:00:00.000 (kAfternoonCloseMs)
// Returns nullopt for < 0 or > kTotalTradingDurationMs.
inline constexpr std::optional<TimestampMs> ContinuousMsToWallMs(
    TimestampMs cont_ms) noexcept {
  if (cont_ms < 0 || cont_ms > kTotalTradingDurationMs) {
    return std::nullopt;
  }
  if (cont_ms < kMorningDurationMs) {
    return kMorningOpenMs + cont_ms;
  }
  return kAfternoonOpenMs + (cont_ms - kMorningDurationMs);
}

}  // namespace algo
