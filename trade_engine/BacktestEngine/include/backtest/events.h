#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <tuple>
#include <type_traits>
#include <variant>

#include "trading_common/types.h"

namespace backtest {

// Non-negative event time in nanoseconds (monotonic simulation clock).
using TimestampNs = std::uint64_t;

// Matches the repository L2 Top-10 book convention.
inline constexpr std::size_t kMaxBookDepth = 10;

// Causal priority levels in ascending execution order at equal ts_ns.
enum class EventPriority : std::uint8_t {
  kPreOpenRoll = 0,    // Pre-open T+1 unfreeze / day roll.
  kReportDeliver = 1,  // Due order/cancel reports delivered to strategy.
  kCancelArrive = 2,   // Exchange cancel arrival.
  kOrderArrive = 3,    // Exchange new order arrival.
  kMarketTick = 4,     // Market book/trade/bar arrival.
  kPostCloseEod = 5,   // Post-close mark-to-market and equity snapshot.
};

static_assert(
    static_cast<std::uint8_t>(EventPriority::kPreOpenRoll) <
    static_cast<std::uint8_t>(EventPriority::kReportDeliver));
static_assert(
    static_cast<std::uint8_t>(EventPriority::kReportDeliver) <
    static_cast<std::uint8_t>(EventPriority::kCancelArrive));
static_assert(
    static_cast<std::uint8_t>(EventPriority::kCancelArrive) <
    static_cast<std::uint8_t>(EventPriority::kOrderArrive));
static_assert(
    static_cast<std::uint8_t>(EventPriority::kOrderArrive) <
    static_cast<std::uint8_t>(EventPriority::kMarketTick));
static_assert(
    static_cast<std::uint8_t>(EventPriority::kMarketTick) <
    static_cast<std::uint8_t>(EventPriority::kPostCloseEod));

struct BookLevel {
  trading::Price price{0};
  trading::Qty qty{0};
};

struct BookSnapshotEvent {
  trading::SymbolId symbol{0};
  TimestampNs ts_ns{0};
  std::array<BookLevel, kMaxBookDepth> bids{};
  std::array<BookLevel, kMaxBookDepth> asks{};
  std::uint8_t bid_count{0};
  std::uint8_t ask_count{0};
};

struct TradeTickEvent {
  trading::SymbolId symbol{0};
  TimestampNs ts_ns{0};
  trading::Price price{0};
  trading::Qty qty{0};
  std::optional<trading::Side> aggressor_side{};
};

struct BarEvent {
  trading::SymbolId symbol{0};
  TimestampNs ts_ns{0};
  trading::Price open{0};
  trading::Price high{0};
  trading::Price low{0};
  trading::Price close{0};
  trading::Qty volume{0};
  trading::Price vwap{0};
  // limit_up == 0 / limit_down == 0 means no price limit constraint
  // (limit price unavailable for the bar).
  trading::Price limit_up{0};
  trading::Price limit_down{0};
};

// Engine contract: on SubmitOrder the engine always ignores and overwrites
// client_order_id (with the engine-assigned order ID) and submit_ts_ns (with
// NowNs()), preventing stale/zero timestamps and client-chosen IDs from
// introducing lookahead bias.
struct OrderRequest {
  trading::OrderId client_order_id{0};
  trading::SymbolId symbol{0};
  trading::Side side{trading::Side::kBuy};
  trading::OrderType order_type{trading::OrderType::kLimit};
  trading::Price price{0};
  trading::Qty qty{0};
  TimestampNs submit_ts_ns{0};
};

struct CancelRequest {
  trading::OrderId client_order_id{0};
  trading::SymbolId symbol{0};
  TimestampNs submit_ts_ns{0};
};

enum class OrderStatus : std::uint8_t {
  kPendingNew = 0,
  kNew = 1,
  kPartiallyFilled = 2,
  kFilled = 3,
  kPendingCancel = 4,
  kCancelled = 5,
  kRejected = 6,
};

enum class RejectReason : std::uint8_t {
  kNone = 0,
  kPriceOutOfLimit = 1,
  kInsufficientCash = 2,
  kInsufficientSellable = 3,
  kInvalidOrder = 4,
  kOrderNotFound = 5,
};

struct OrderUpdateEvent {
  trading::OrderId client_order_id{0};
  trading::SymbolId symbol{0};
  OrderStatus status{OrderStatus::kPendingNew};
  trading::Qty leaves_qty{0};
  trading::Qty cum_qty{0};
  RejectReason reject_reason{RejectReason::kNone};
  TimestampNs ts_ns{0};
};

struct FillEvent {
  trading::OrderId client_order_id{0};
  trading::TradeId trade_id{0};
  trading::SymbolId symbol{0};
  trading::Side side{trading::Side::kBuy};
  trading::Price fill_price{0};
  trading::Qty fill_qty{0};
  // Fixed-point currency amounts (same scale as trading::Price).
  trading::Price fee{0};
  trading::Price stamp_tax{0};
  TimestampNs ts_ns{0};
};

struct PreOpenRollEvent {
  // Trading day key, typically YYYYMMDD.
  std::uint32_t trading_day_key{0};
  TimestampNs ts_ns{0};
};

struct PostCloseEodEvent {
  // Trading day key, typically YYYYMMDD.
  std::uint32_t trading_day_key{0};
  TimestampNs ts_ns{0};
};

using EventPayload = std::variant<
    PreOpenRollEvent, OrderUpdateEvent, FillEvent, CancelRequest,
    OrderRequest, BookSnapshotEvent, TradeTickEvent, BarEvent,
    PostCloseEodEvent>;

static_assert(std::is_trivially_copyable_v<BookSnapshotEvent>);
static_assert(std::is_trivially_copyable_v<BarEvent>);
static_assert(std::is_trivially_copyable_v<EventPayload>);

struct Event {
  TimestampNs ts_ns{0};
  EventPriority priority{EventPriority::kMarketTick};
  std::uint64_t seq{0};
  EventPayload payload{};
};

static_assert(std::is_trivially_copyable_v<Event>);

// True when lhs precedes rhs in the total event order (ts_ns, priority, seq).
inline constexpr bool CompareEventKey(const Event& lhs,
                                      const Event& rhs) noexcept {
  return std::tie(lhs.ts_ns, lhs.priority, lhs.seq) <
         std::tie(rhs.ts_ns, rhs.priority, rhs.seq);
}

// Comparator for std::priority_queue to obtain a min-heap on event key.
struct EventGreater {
  constexpr bool operator()(const Event& lhs, const Event& rhs) const noexcept {
    return CompareEventKey(rhs, lhs);
  }
};

}  // namespace backtest
