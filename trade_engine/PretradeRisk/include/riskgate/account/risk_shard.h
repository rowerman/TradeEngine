#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "matchcore/common/mpsc_queue.h"
#include "riskgate/account/account_context.h"
#include "riskgate/gateway/config_kv_store.h"
#include "riskgate/rules/balance_rule.h"
#include "riskgate/rules/cancel_ratio_rule.h"
#include "riskgate/rules/pipeline.h"
#include "riskgate/rules/price_cage_rule.h"
#include "riskgate/rules/price_limit_rule.h"
#include "riskgate/rules/rate_limit_rule.h"
#include "riskgate/rules/stp_rule.h"
#include "trading_common/events.h"
#include "trading_common/spin_wait.h"

namespace riskgate {

inline constexpr std::size_t kRiskShardInputCapacity = 4096;

// 双边成交按当前账户在成交中的角色拆分。
struct AccountTradeTask {
  trading::TradeEvent event;
  trading::Side account_side{trading::Side::kBuy};
};

using RiskOrderLifecycleEvent =
    std::variant<trading::OrderAckEvent,
                 trading::OrderCanceledEvent,
                 trading::OrderRejectedEvent>;

using RiskShardTask =
    std::variant<trading::RiskOrderRequest, AccountTradeTask,
                 RiskOrderLifecycleEvent>;

// 可选可空观测回调，保持 PretradeRisk 与 telemetry 零依赖解耦。
struct RiskTelemetryHooks {
  void* context{nullptr};
  void (*on_decision)(void* context, std::uint64_t req_id,
                      trading::TraceAndOrderMeta& meta,
                      bool accepted){nullptr};
  void (*on_backpressure)(void* context){nullptr};
  void (*on_queue_depth)(void* context, std::size_t depth){nullptr};
};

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
      matchcore::MpscQueue<RiskShardTask, kRiskShardInputCapacity>;

  RiskShard(ConfigKvStore& config, InputQueue& input,
            DecisionQueue& decisions,
            trading::SpinWaitPolicy wait_policy =
                trading::SpinWaitPolicy::kTiered)
      : config_(config),
        input_(input),
        decisions_(decisions),
        wait_(wait_policy) {
    input_batch_.reserve(256);
  }

  RiskShard(const RiskShard&) = delete;
  RiskShard& operator=(const RiskShard&) = delete;

  void SetTelemetryHooks(RiskTelemetryHooks hooks) noexcept {
    telemetry_hooks_ = hooks;
  }

  bool RegisterAccount(trading::AccountId account_id,
                       std::int64_t available_cash) {
    if (available_cash < 0) {
      return false;
    }
    return accounts_
        .try_emplace(account_id, account_id, available_cash)
        .second;
  }

  // 仅由启动控制面写入已完成校验的账户状态。
  void LoadAccount(AccountContext account) {
    accounts_.insert_or_assign(account.account_id(),
                               std::move(account));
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

  // 单次批量消费请求或回报，并完成对应账户状态更新。
  std::size_t ProcessAvailable(std::size_t max_requests) {
    const std::size_t received =
        input_.PopBatch(input_batch_, max_requests);
    if (received > 0 && telemetry_hooks_.on_queue_depth != nullptr) {
      telemetry_hooks_.on_queue_depth(telemetry_hooks_.context,
                                      input_.ApproxSize());
    }
    for (const RiskShardTask& task : input_batch_) {
      ProcessTask(task);
    }
    return received;
  }

  // 持续处理任务；收到停止请求后排空已进入入口队列的任务。
  void Run(std::stop_token stop_token) {
    while (!stop_token.stop_requested()) {
      if (ProcessAvailable(256) == 0) {
        wait_.Wait();
      } else {
        wait_.Reset();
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
      if (telemetry_hooks_.on_backpressure != nullptr) {
        telemetry_hooks_.on_backpressure(telemetry_hooks_.context);
      }
      wait_.Wait();
    }
    wait_.Reset();
  }

  void ProcessTask(const RiskShardTask& task) {
    std::visit(
        [this](const auto& value) {
          using Task = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<Task,
                                      trading::RiskOrderRequest>) {
            const trading::RiskDecision decision = Evaluate(value);
            if (telemetry_hooks_.on_decision != nullptr) {
              trading::TraceAndOrderMeta meta = value.command.meta;
              telemetry_hooks_.on_decision(
                  telemetry_hooks_.context, value.command.req_id,
                  meta, decision.approved);
            }
            PublishDecision(decision);
          } else if constexpr (std::is_same_v<Task,
                                             AccountTradeTask>) {
            ApplyTrade(value);
          } else {
            ApplyOrderEvent(value);
          }
        },
        task);
  }

  void ApplyTrade(const AccountTradeTask& task) {
    AccountContext* account = nullptr;
    if (task.account_side == trading::Side::kBuy) {
      account = FindAccount(task.event.BuyerAccountId());
    } else if (task.account_side == trading::Side::kSell) {
      account = FindAccount(task.event.SellerAccountId());
    }
    if (account == nullptr ||
        account->ApplyTrade(task.event, task.account_side) !=
            AccountEventStatus::kOk) {
      return;
    }

    const bool is_taker =
        task.account_side == task.event.aggressor_side;
    const trading::OrderId order_id =
        is_taker ? task.event.taker_order_id
                 : task.event.maker_order_id;
    const trading::Qty leaves_qty =
        is_taker ? task.event.taker_leaves_qty
                 : task.event.maker_leaves_qty;
    static_cast<void>(
        account->self_trade_prevention.UpdateLeaves(order_id,
                                                    leaves_qty));
  }

  void ApplyOrderEvent(const RiskOrderLifecycleEvent& event) {
    std::visit(
        [this](const auto& value) {
          using Event = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<
                            Event, trading::OrderCanceledEvent>) {
            AccountContext* account =
                FindAccount(value.account_id);
            if (account == nullptr ||
                account->ApplyCanceled(value) !=
                    AccountEventStatus::kOk) {
              return;
            }

            const OrderFreezeRecord* record =
                account->balance.FindFreezeRecord(value.order_id);
            if (record != nullptr) {
              static_cast<void>(
                  account->self_trade_prevention.UpdateLeaves(
                      value.order_id, record->leaves_qty));
            } else {
              static_cast<void>(
                  account->self_trade_prevention.RemoveOrder(
                      value.order_id));
            }
          }
        },
        event);
  }

  ConfigKvStore& config_;
  InputQueue& input_;
  DecisionQueue& decisions_;
  std::unordered_map<trading::AccountId, AccountContext> accounts_;
  std::vector<RiskShardTask> input_batch_;
  RiskPipeline<CancelRatioRule, RateLimitRule, PriceLimitRule,
               PriceCageRule, SelfTradePreventionRule, BalanceRule>
      pipeline_{CancelRatioRule{}, RateLimitRule{}, PriceLimitRule{},
                PriceCageRule{}, SelfTradePreventionRule{},
                BalanceRule{}};
  trading::SpinWait wait_;
  RiskTelemetryHooks telemetry_hooks_{};
};

}  // namespace riskgate
