#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "matchcore/common/mpsc_queue.h"
#include "riskgate/account/risk_shard.h"
#include "riskgate/gateway/config_kv_store.h"
#include "riskgate/gateway/matchcore_event_adapter.h"
#include "trading_common/events.h"

namespace riskgate {

template <typename Queue>
concept OrderCommandQueue = requires(
    Queue& queue, const trading::OrderCommand& command) {
  { queue.Push(command) } -> std::convertible_to<bool>;
};

// 按 account_id % M 路由请求，并管理 M 个串行账户分片。
template <std::size_t ShardCount, OrderCommandQueue MatchCoreQueue>
  requires(ShardCount > 0)
class RiskGateway : public MatchEventRouter {
 public:
  using ShardQueue =
      matchcore::MpscQueue<RiskShardTask, kRiskShardInputCapacity>;
  using DecisionQueue =
      matchcore::MpscQueue<trading::RiskDecision, 8192>;
  using Shard = RiskShard<DecisionQueue>;

  RiskGateway(ConfigKvStore& config, MatchCoreQueue& matchcore_input)
      : config_(config), matchcore_input_(matchcore_input) {
    shards_.reserve(ShardCount);
    for (std::size_t shard_id = 0; shard_id < ShardCount; ++shard_id) {
      shards_.push_back(std::make_unique<Shard>(
          config_, shard_inputs_[shard_id], decisions_));
    }
  }

  RiskGateway(const RiskGateway&) = delete;
  RiskGateway& operator=(const RiskGateway&) = delete;

  ~RiskGateway() override { Stop(); }

  void SetTelemetryHooks(RiskTelemetryHooks hooks) noexcept {
    telemetry_hooks_ = hooks;
    for (const std::unique_ptr<Shard>& shard : shards_) {
      shard->SetTelemetryHooks(hooks);
    }
  }

  static constexpr std::size_t ShardIndexForAccount(
      trading::AccountId account_id) noexcept {
    return account_id % ShardCount;
  }

  // 账户状态必须在启动分片线程前完成注册。
  bool RegisterAccount(trading::AccountId account_id,
                       std::int64_t available_cash) {
    if (started_.load(std::memory_order_acquire)) {
      return false;
    }
    return shards_[ShardIndexForAccount(account_id)]
        ->RegisterAccount(account_id, available_cash);
  }

  // 启动前批量恢复 OmsLedger 导出的账户、持仓和活跃冻结记录。
  bool LoadInitialState(
      std::span<const AccountInitialState> states) {
    if (started_.load(std::memory_order_acquire)) {
      return false;
    }

    std::unordered_set<trading::AccountId> account_ids;
    account_ids.reserve(states.size());
    for (const AccountInitialState& state : states) {
      if (!account_ids.insert(state.account_id).second ||
          FindAccount(state.account_id) != nullptr) {
        return false;
      }
    }

    std::vector<AccountContext> staged;
    staged.reserve(states.size());
    for (const AccountInitialState& state : states) {
      std::optional<AccountContext> account =
          AccountContext::FromInitialState(state);
      if (!account.has_value()) {
        return false;
      }
      staged.push_back(std::move(*account));
    }

    for (AccountContext& account : staged) {
      const trading::AccountId account_id = account.account_id();
      shards_[ShardIndexForAccount(account_id)]
          ->LoadAccount(std::move(account));
    }
    return true;
  }

  // 账户持仓必须在启动分片线程前完成注册。
  bool SetAvailablePosition(trading::AccountId account_id,
                            trading::SymbolId symbol_id,
                            trading::Qty available_qty) {
    if (started_.load(std::memory_order_acquire)) {
      return false;
    }
    return shards_[ShardIndexForAccount(account_id)]
        ->SetAvailablePosition(account_id, symbol_id, available_qty);
  }

  bool Start() {
    if (stopped_.load(std::memory_order_acquire) ||
        started_.exchange(true, std::memory_order_acq_rel)) {
      return false;
    }

    for (std::size_t shard_id = 0; shard_id < ShardCount; ++shard_id) {
      workers_[shard_id] = std::jthread(
          [this, shard_id](std::stop_token stop_token) {
            shards_[shard_id]->Run(stop_token);
          });
    }
    return true;
  }

  // 停止前调用方必须先停止请求生产者；分片会排空已入队请求。
  void Stop() {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
      stopped_.store(true, std::memory_order_release);
      return;
    }

    for (std::jthread& worker : workers_) {
      worker.request_stop();
    }
    for (std::jthread& worker : workers_) {
      worker.join();
    }
    stopped_.store(true, std::memory_order_release);
  }

  // OmsLedger 多生产者提交；队列满时阻塞反压。
  bool Submit(const trading::RiskOrderRequest& request) {
    return EnqueueTask(request.command.account_id, request);
  }

  bool EnqueueTrade(const trading::TradeEvent& event,
                    trading::Side account_side) override {
    trading::AccountId account_id = 0;
    if (account_side == trading::Side::kBuy) {
      account_id = event.BuyerAccountId();
    } else if (account_side == trading::Side::kSell) {
      account_id = event.SellerAccountId();
    } else {
      return false;
    }
    return EnqueueTask(
        account_id,
        AccountTradeTask{.event = event,
                         .account_side = account_side});
  }

  bool EnqueueOrderEvent(
      const trading::MatchEvent& event) override {
    if (const auto* ack =
            std::get_if<trading::OrderAckEvent>(&event)) {
      return EnqueueTask(
          ack->account_id,
          RiskOrderLifecycleEvent{*ack});
    }
    if (const auto* canceled =
            std::get_if<trading::OrderCanceledEvent>(&event)) {
      return EnqueueTask(
          canceled->account_id,
          RiskOrderLifecycleEvent{*canceled});
    }
    if (const auto* rejected =
            std::get_if<trading::OrderRejectedEvent>(&event)) {
      return EnqueueTask(
          rejected->account_id,
          RiskOrderLifecycleEvent{*rejected});
    }
    return false;
  }

  // 单消费者批量读取风控决策；返回前清空 output。
  std::size_t PopDecisions(
      std::vector<trading::RiskDecision>& output,
      std::size_t max_decisions) {
    return decisions_.PopBatch(output, max_decisions);
  }

  // OmsLedger 落盘冻结成功后，将不含费率的命令投递到 MatchCore 入口。
  bool PublishToMatchCore(const trading::OrderCommand& command) {
    if (!started_.load(std::memory_order_acquire) ||
        stopped_.load(std::memory_order_acquire)) {
      return false;
    }
    while (!matchcore_input_.Push(command)) {
      if (telemetry_hooks_.on_backpressure != nullptr) {
        telemetry_hooks_.on_backpressure(telemetry_hooks_.context);
      }
      if (!started_.load(std::memory_order_acquire) ||
          stopped_.load(std::memory_order_acquire)) {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }

  // 仅允许在分片线程启动前或停止后调用。
  AccountContext* FindAccount(trading::AccountId account_id) {
    return shards_[ShardIndexForAccount(account_id)]
        ->FindAccount(account_id);
  }

  const AccountContext* FindAccount(
      trading::AccountId account_id) const {
    return shards_[ShardIndexForAccount(account_id)]
        ->FindAccount(account_id);
  }

 private:
  bool EnqueueTask(trading::AccountId account_id,
                   const RiskShardTask& task) {
    if (!started_.load(std::memory_order_acquire) ||
        stopped_.load(std::memory_order_acquire)) {
      return false;
    }

    ShardQueue& queue =
        shard_inputs_[ShardIndexForAccount(account_id)];
    while (!queue.Push(task)) {
      if (telemetry_hooks_.on_backpressure != nullptr) {
        telemetry_hooks_.on_backpressure(telemetry_hooks_.context);
      }
      if (!started_.load(std::memory_order_acquire) ||
          stopped_.load(std::memory_order_acquire)) {
        return false;
      }
      std::this_thread::yield();
    }
    if (telemetry_hooks_.on_queue_depth != nullptr) {
      telemetry_hooks_.on_queue_depth(telemetry_hooks_.context,
                                      queue.ApproxSize());
    }
    return true;
  }

  ConfigKvStore& config_;
  MatchCoreQueue& matchcore_input_;
  std::array<ShardQueue, ShardCount> shard_inputs_;
  DecisionQueue decisions_;
  std::vector<std::unique_ptr<Shard>> shards_;
  std::array<std::jthread, ShardCount> workers_;
  std::atomic<bool> started_{false};
  std::atomic<bool> stopped_{false};
  RiskTelemetryHooks telemetry_hooks_{};
};

}  // namespace riskgate
