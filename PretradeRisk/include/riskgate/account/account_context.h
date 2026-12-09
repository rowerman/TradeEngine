#pragma once

#include <cstdint>

#include "riskgate/rules/balance_rule.h"
#include "riskgate/rules/rate_limit_rule.h"
#include "riskgate/rules/stp_rule.h"
#include "trading_common/events.h"

namespace riskgate {

// 账户成交或撤单回报的结算结果。
enum class AccountEventStatus {
  kOk,
  kUnknownOrder,
  kInvalidEvent,
  kInconsistentState,
  kOverflow,
};

// 单个账户的余额、持仓和订单冻结状态。
class AccountContext {
 public:
  explicit AccountContext(trading::AccountId account_id,
                          std::int64_t available_cash = 0)
      : balance(available_cash), account_id_(account_id) {}

  trading::AccountId account_id() const noexcept { return account_id_; }

  BalanceState balance;
  RateLimitState rate_limit;
  SelfTradePreventionState self_trade_prevention;

  // account_side 指定当前账户在双边成交中的买方或卖方角色。
  AccountEventStatus ApplyTrade(const trading::TradeEvent& event,
                                trading::Side account_side);

  // 释放撤单回报对应的剩余冻结。
  AccountEventStatus ApplyCanceled(
      const trading::OrderCanceledEvent& event);

 private:
  trading::AccountId account_id_{0};
};

}  // namespace riskgate
