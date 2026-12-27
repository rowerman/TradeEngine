#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <utility>

#include "trading_common/types.h"

namespace surveillance {

enum class RuleKind : std::uint8_t {
  kSpoofing = 0,
  kWashTrade,
  kLayering,
  kMomentumIgnition,
  kAbnormalCancelRatio,
  kAuctionManipulation,
  kSurveillanceGap,
};

enum class Severity : std::uint8_t {
  kInfo = 0,
  kLow,
  kMedium,
  kHigh,
  kCritical,
};

enum class SurveillanceEventKind : std::uint8_t {
  kOrderNew = 0,
  kOrderCancel,
  kOrderReject,
  kTrade,
  kBookTop,
  kReferencePrice,
  kSessionPhaseChange,
  kGap,
};

// Canonical normalized event consumed by detectors and recorded for replay.
// Field conventions:
//   kOrderNew/kOrderCancel/kOrderReject: account_id owns order_id.
//   kTrade: side and account_id are the aggressor/taker side and account,
//           counterparty_id is the maker, order_id is the aggressor order id.
//   kBookTop: one event per side; side == kBuy is best bid, kSell is best ask.
//   kGap: seq_end carries the last lost seq, so [seq_no, seq_end] spans
//         [prev_seq + 1, new_seq]; account_id == 0.
// For non-gap events seq_end is 0 or equal to seq_no.
struct SurveillanceEvent {
  std::uint64_t event_ts_ns{0};
  trading::SeqNum seq_no{0};
  std::uint64_t seq_end{0};
  SurveillanceEventKind event_kind{SurveillanceEventKind::kOrderNew};
  trading::Side side{trading::Side::kBuy};
  trading::OrderType order_type{trading::OrderType::kLimit};
  trading::SessionPhase session_phase{trading::SessionPhase::kContinuous};
  trading::SymbolId symbol_id{0};
  trading::AccountId account_id{0};
  trading::AccountId counterparty_id{0};
  trading::OrderId order_id{0};
  trading::TradeId trade_id{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::Price reference_price{0};
};

// F3.2 SHA-256 serialization must serialize fields canonically rather than
// raw-hashing double padding/representation.
struct AlertEvent {
  std::uint64_t alert_id{0};
  std::uint64_t ts_ns{0};
  RuleKind rule{RuleKind::kSpoofing};
  Severity severity{Severity::kLow};
  std::uint8_t pad0[6]{};
  trading::AccountId account_id{0};
  trading::AccountId counterparty_id{0};
  trading::SymbolId symbol_id{0};
  std::uint8_t pad1[4]{};
  std::uint64_t evidence_seq_start{0};
  std::uint64_t evidence_seq_end{0};
  std::uint32_t suppressed_count{0};
  std::uint32_t reserved{0};
  double score{0.0};
  char summary[128]{};
};

static_assert(std::is_standard_layout_v<SurveillanceEvent>);
static_assert(std::is_trivially_copyable_v<SurveillanceEvent>);
static_assert(std::has_unique_object_representations_v<SurveillanceEvent>);
static_assert(sizeof(SurveillanceEvent) <= 128);
static_assert(sizeof(SurveillanceEvent) == 88);

static_assert(std::is_standard_layout_v<AlertEvent>);
static_assert(std::is_trivially_copyable_v<AlertEvent>);
static_assert(sizeof(AlertEvent) <= 224);
static_assert(sizeof(AlertEvent) == 208);

// Copies at most sizeof(alert.summary) - 1 bytes and always NUL-terminates,
// zero-filling any remainder so reuse never leaves stale bytes.
inline void CopySummary(AlertEvent& alert, std::string_view text) noexcept {
  constexpr std::size_t kMaxChars = sizeof(alert.summary) - 1;
  const std::size_t copy_len = text.size() < kMaxChars ? text.size() : kMaxChars;
  if (copy_len > 0) {
    std::memmove(alert.summary, text.data(), copy_len);
  }
  std::memset(alert.summary + copy_len, 0, sizeof(alert.summary) - copy_len);
}

inline constexpr std::pair<trading::AccountId, trading::AccountId>
CanonicalAccountPair(trading::AccountId a, trading::AccountId b) noexcept {
  return a < b ? std::pair{a, b} : std::pair{b, a};
}

}  // namespace surveillance
