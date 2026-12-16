#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace trading {

using Price = std::int64_t;
using Qty = std::int64_t;
using OrderId = std::uint64_t;
using TradeId = std::uint64_t;
using AccountId = std::uint64_t;
using SymbolId = std::uint32_t;
using SeqNum = std::uint64_t;

// 订单在入口、风控、撮合和回报阶段共享的定序与打点元数据。
struct alignas(64) TraceAndOrderMeta {
  SeqNum seq_no{0};
  std::uint64_t term_epoch{0};
  std::uint64_t ts_ingress_ns{0};
  std::uint64_t ts_risk_ns{0};
  std::uint64_t ts_match_ns{0};
  std::uint64_t ts_egress_ns{0};
  std::uint16_t event_type{0};
  std::uint8_t session_phase{0};
  std::uint8_t flags{0};
  std::uint8_t reserved[12]{};
};

enum class Side : std::uint8_t {
  kBuy = 0,
  kSell = 1,
};

enum class OrderType : std::uint8_t {
  kLimit = 0,   // 限价单
  kMarket = 1,  // 市价单
  kIOC = 2,     // 不挂到盘口的限价单
  kFOK = 3,     // 一次性买穿盘口的、不挂到盘口的单
};

enum class CmdType : std::uint8_t {
  kNewOrder = 0,
  kCancelOrder = 1,
};

enum class SessionPhase : std::uint8_t {
  kPreOpen = 0,
  kOpeningAuction = 1,
  kContinuous = 2,
  kBreak = 3,
  kClosingAuction = 4,
  kClosed = 5,
};

static_assert(sizeof(Price) == 8);
static_assert(sizeof(Qty) == 8);
static_assert(sizeof(OrderId) == 8);
static_assert(sizeof(TradeId) == 8);
static_assert(sizeof(AccountId) == 8);
static_assert(sizeof(SymbolId) == 4);
static_assert(sizeof(SeqNum) == 8);
static_assert(std::is_standard_layout_v<TraceAndOrderMeta>);
static_assert(std::is_trivially_copyable_v<TraceAndOrderMeta>);
static_assert(sizeof(TraceAndOrderMeta) == 64);
static_assert(alignof(TraceAndOrderMeta) == 64);
static_assert(offsetof(TraceAndOrderMeta, event_type) == 48);
static_assert(offsetof(TraceAndOrderMeta, reserved) == 52);
static_assert(std::is_enum_v<Side>);
static_assert(std::is_enum_v<OrderType>);
static_assert(std::is_enum_v<CmdType>);
static_assert(std::is_enum_v<SessionPhase>);

}  // namespace trading
