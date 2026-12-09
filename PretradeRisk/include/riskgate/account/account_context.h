#pragma once

#include <cstdint>
#include <optional>
#include <vector>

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

// 单个标的的冷启动持仓快照。
struct PositionInitialState {
  trading::SymbolId symbol_id{0};
  trading::Qty available_qty{0};
  trading::Qty frozen_qty{0};
};

// OmsLedger 导出的一次性账户恢复数据。
struct AccountInitialState {
  trading::AccountId account_id{0};
  std::int64_t available_cash{0};
  std::int64_t frozen_cash{0};
  std::vector<PositionInitialState> positions;
  std::vector<OrderFreezeRecord> active_orders;
};

// 单个账户的余额、持仓和订单冻结状态。
class AccountContext {
 public:
  explicit AccountContext(trading::AccountId account_id,
                          std::int64_t available_cash = 0)
      : balance(available_cash), account_id_(account_id) {}

  trading::AccountId account_id() const noexcept { return account_id_; }

  // 完整校验快照后构造账户；失败时不产生部分状态。
  static std::optional<AccountContext> FromInitialState(
      const AccountInitialState& state);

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
