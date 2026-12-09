#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "matchcore/common/mpsc_queue.h"
#include "riskgate/account/account_context.h"
#include "riskgate/gateway/config_kv_store.h"
#include "riskgate/rules/balance_rule.h"
#include "riskgate/rules/pipeline.h"
#include "riskgate/rules/price_limit_rule.h"
#include "riskgate/rules/rate_limit_rule.h"
#include "riskgate/rules/stp_rule.h"
#include "trading_common/events.h"

namespace riskgate {

inline constexpr std::size_t kRiskShardInputCapacity = 4096;

template <typename Queue>
concept RiskDecisionQueue = requires(Queue& queue,
                                     const trading::RiskDecision& decision) {
  { queue.Push(decision) } -> std::convertible_to<bool>;
};

// 单个账户分片；入口队列和账户状态仅由所属线程消费。
template <RiskDecisionQueue DecisionQueue>
class RiskShard {
 public:
  using InputQueue =
      matchcore::MpscQueue<trading::RiskOrderRequest,
                           kRiskShardInputCapacity>;

  RiskShard(ConfigKvStore& config, InputQueue& input,
            DecisionQueue& decisions)
      : config_(config),
        input_(input),
        decisions_(decisions) {
    input_batch_.reserve(256);
  }

  RiskShard(const RiskShard&) = delete;
  RiskShard& operator=(const RiskShard&) = delete;

  bool RegisterAccount(trading::AccountId account_id,
                       std::int64_t available_cash) {
    if (available_cash < 0) {
      return false;
    }
    return accounts_
        .try_emplace(account_id, account_id, available_cash)
        .second;
  }

  bool SetAvailablePosition(trading::AccountId account_id,
                            trading::SymbolId symbol_id,
                            trading::Qty available_qty) {
    AccountContext* account = FindAccount(account_id);
    return account != nullptr &&
           account->balance.SetAvailablePosition(symbol_id,
                                                 available_qty);
  }

  // 仅允许在分片线程启动前或停止后调用。
  AccountContext* FindAccount(trading::AccountId account_id) {
    const auto account = accounts_.find(account_id);
    return account == accounts_.end() ? nullptr : &account->second;
  }

  const AccountContext* FindAccount(
      trading::AccountId account_id) const {
    const auto account = accounts_.find(account_id);
    return account == accounts_.end() ? nullptr : &account->second;
  }

  // 单次批量消费请求并回写对应决策。
  std::size_t ProcessAvailable(std::size_t max_requests) {
    const std::size_t received =
        input_.PopBatch(input_batch_, max_requests);
    for (const trading::RiskOrderRequest& request : input_batch_) {
      PublishDecision(Evaluate(request));
    }
    return received;
  }

  // 持续处理请求；收到停止请求后排空已进入入口队列的请求。
  void Run(std::stop_token stop_token) {
    while (!stop_token.stop_requested()) {
      if (ProcessAvailable(256) == 0) {
        std::this_thread::yield();
      }
    }
    while (ProcessAvailable(256) != 0) {
    }
  }

 private:
  static bool IsValidEnvelope(
      const trading::RiskOrderRequest& request) noexcept {
    const trading::OrderCommand& command = request.command;
    const bool valid_cmd_type =
        command.cmd_type == trading::CmdType::kNewOrder ||
        command.cmd_type == trading::CmdType::kCancelOrder;
    const bool valid_side = command.side == trading::Side::kBuy ||
                            command.side == trading::Side::kSell;
    return command.req_id != 0 && command.order_id != 0 &&
           command.qty > 0 && valid_cmd_type && valid_side;
  }

  trading::RiskDecision Evaluate(
      const trading::RiskOrderRequest& request) {
    if (!IsValidEnvelope(request)) {
      return MakeRejectDecision(
          request.command, trading::RejectReason::kInvalidOrder);
    }

    AccountContext* account =
        FindAccount(request.command.account_id);
    if (account == nullptr) {
      return MakeRejectDecision(
          request.command, trading::RejectReason::kSystemUnavailable);
    }

    const auto config = config_.AcquireRead();
    const trading::RiskDecision decision =
        pipeline_.Evaluate(request, *account, *config);
    if (!decision.approved) {
      return decision;
    }

    if (request.command.cmd_type ==
        trading::CmdType::kCancelOrder) {
      account->rate_limit.RecordCancel();
      return decision;
    }

    account->rate_limit.RecordOrder();
    static_cast<void>(
        account->self_trade_prevention.AddOrder(request.command));
    return decision;
  }

  void PublishDecision(const trading::RiskDecision& decision) {
    while (!decisions_.Push(decision)) {
      std::this_thread::yield();
    }
  }

  ConfigKvStore& config_;
  InputQueue& input_;
  DecisionQueue& decisions_;
  std::unordered_map<trading::AccountId, AccountContext> accounts_;
  std::vector<trading::RiskOrderRequest> input_batch_;
  RiskPipeline<RateLimitRule, PriceLimitRule,
               SelfTradePreventionRule, BalanceRule>
      pipeline_{RateLimitRule{}, PriceLimitRule{},
                SelfTradePreventionRule{}, BalanceRule{}};
};

}  // namespace riskgate
