#pragma once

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

static_assert(sizeof(Price) == 8);
static_assert(sizeof(Qty) == 8);
static_assert(sizeof(OrderId) == 8);
static_assert(sizeof(TradeId) == 8);
static_assert(sizeof(AccountId) == 8);
static_assert(sizeof(SymbolId) == 4);
static_assert(sizeof(SeqNum) == 8);
static_assert(std::is_enum_v<Side>);
static_assert(std::is_enum_v<OrderType>);
static_assert(std::is_enum_v<CmdType>);

}  // namespace trading
