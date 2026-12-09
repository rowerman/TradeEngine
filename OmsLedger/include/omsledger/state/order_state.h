#pragma once

#include <cstdint>
#include <type_traits>
#include <variant>

#include "trading_common/events.h"

namespace oms {

// 新单已创建，等待风控或进入撮合。
struct StateCreated {
  trading::Qty req_qty{0};
  trading::Price limit_price{0};
};

// 订单正在撮合；费用条款和冻结信息保持不可变。
struct StateWorking {
  trading::Qty leaves_qty{0};
  trading::Qty cum_qty{0};
  trading::Price orig_freeze_price{0};
  std::int64_t frozen_cash{0};
  trading::OrderFeeTerms fee_terms{};
};

// 订单已全部成交。
struct StateFilled {
  trading::Qty filled_qty{0};
  trading::Price avg_price{0};
  std::int64_t total_fee{0};
};

// 订单已撤销，记录已成交和撤销数量。
struct StateCanceled {
  trading::Qty filled_qty{0};
  trading::Qty canceled_qty{0};
};

// 订单被拒绝。
struct StateRejected {
  trading::RejectReason reject_reason{trading::RejectReason::kNone};
};

using OrderState = std::variant<StateCreated, StateWorking, StateFilled,
                                StateCanceled, StateRejected>;

template <typename... Visitors>
struct overloaded : Visitors... {
  using Visitors::operator()...;
};

template <typename... Visitors>
overloaded(Visitors...) -> overloaded<Visitors...>;

// 通过显式穷举访问器判断订单是否已进入终态。
constexpr bool IsTerminal(const OrderState& state) noexcept {
  return std::visit(
      overloaded{
          [](const StateCreated&) constexpr noexcept { return false; },
          [](const StateWorking&) constexpr noexcept { return false; },
          [](const StateFilled&) constexpr noexcept { return true; },
          [](const StateCanceled&) constexpr noexcept { return true; },
          [](const StateRejected&) constexpr noexcept { return true; },
      },
      state);
}

static_assert(sizeof(StateCreated) == 16);
static_assert(sizeof(StateWorking) == 40);
static_assert(sizeof(StateFilled) == 24);
static_assert(sizeof(StateCanceled) == 16);
static_assert(sizeof(StateRejected) == 1);
static_assert(sizeof(OrderState) == 48);
static_assert(alignof(OrderState) == 8);
static_assert(std::variant_size_v<OrderState> == 5);

}  // namespace oms
