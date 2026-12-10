#include "tradebridge/runtime/trading_runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "feedhub/aggregator/bar_aggregator.h"
#include "feedhub/protocol/gap_detector.h"
#include "matchcore/engine/matching_shard.h"
#include "matchcore/engine/sequencer.h"
#include "omsledger/integration/matchcore_event_adapter.h"
#include "raftpd/metadata/id_allocator.h"
#include "riskgate/gateway/matchcore_event_adapter.h"
#include "riskgate/gateway/risk_gateway.h"
#include "trading_common/events.h"

namespace tradebridge {
namespace {

constexpr std::size_t kRiskShardCount = 4;
constexpr std::size_t kMatchShardCount = 4;
constexpr std::size_t kMatchCoreInputCapacity = 8192;
constexpr std::size_t kSequencerShardCapacity = 2048;
constexpr std::size_t kMatchingOutputCapacity =
    matchcore::kEgressQueueCapacity;
constexpr std::size_t kOrderCapacityPerShard = 8192;
constexpr std::size_t kBatchSize = 256;
constexpr std::size_t kTradeIdBlockSize = 1024;

using Sequencer =
    matchcore::Sequencer<kMatchShardCount, kMatchCoreInputCapacity,
                         kSequencerShardCapacity, kBatchSize>;
using MatchShard =
    matchcore::MatchingShard<kOrderCapacityPerShard,
                             kSequencerShardCapacity,
                             kMatchingOutputCapacity>;
using RiskGateway =
    riskgate::RiskGateway<kRiskShardCount, Sequencer::InputQueue>;

struct SubmissionState {
  std::promise<oms::OrderPipelineResult> promise;
};

class RuntimeMatchCoreSink final : public oms::MatchCoreCommandSink {
 public:
  explicit RuntimeMatchCoreSink(RiskGateway& risk_gateway)
      : risk_gateway_(risk_gateway) {}

  bool Publish(const trading::OrderCommand& command) override {
    return risk_gateway_.PublishToMatchCore(command);
  }

 private:
  RiskGateway& risk_gateway_;
};

class RuntimeOmsEventSink final : public matchcore::MatchEventSink {
 public:
  RuntimeOmsEventSink(oms::ReportDispatcher& reports,
                      std::mutex& trade_mutex,
                      std::map<trading::SymbolId, trading::Qty>& trade_qty)
      : reports_(reports),
        trade_mutex_(trade_mutex),
        trade_qty_(trade_qty) {}

  void PublishMatchEvent(const trading::MatchEvent& event) override {
    if (const auto* trade =
            std::get_if<trading::TradeEvent>(&event)) {
      std::lock_guard lock(trade_mutex_);
      trade_qty_[trade->symbol_id] += trade->exec_qty;
    }
    reports_.Enqueue(event);
  }

 private:
  oms::ReportDispatcher& reports_;
  std::mutex& trade_mutex_;
  std::map<trading::SymbolId, trading::Qty>& trade_qty_;
};

class RuntimeWorkingStore final : public oms::OrderWorkingStore {
 public:
  RuntimeWorkingStore(oms::OrderWorkingStore& downstream,
                      oms::ReportDispatcher& reports,
                      std::mutex& report_mutex)
      : downstream_(downstream),
        reports_(reports),
        report_mutex_(report_mutex) {}

  raftproxy::Task<oms::OrderCommitStatus> CommitWorking(
      const oms::WorkingOrderCommit& commit) override {
    // Working 先落盘，再登记内存状态，确保回报不会先于订单进入 OMS。
    const oms::OrderCommitStatus status =
        co_await downstream_.CommitWorking(commit);
    if (status != oms::OrderCommitStatus::kCommitted) {
      co_return status;
    }

    const oms::OrderMachineContext context{
        .order_id = commit.command.order_id,
        .account_id = commit.command.account_id,
        .symbol_id = commit.command.symbol_id,
        .side = commit.command.side,
        .orig_freeze_price = commit.orig_freeze_price,
        .frozen_cash = commit.frozen_cash,
        .fee_terms = commit.fee_terms,
    };
    const oms::OrderState initial_state = oms::StateCreated{
        .req_qty = commit.command.qty,
        .limit_price = commit.command.price,
    };

    std::lock_guard lock(report_mutex_);
    co_return reports_.RegisterOrder(context, initial_state)
                  ? oms::OrderCommitStatus::kCommitted
                  : oms::OrderCommitStatus::kError;
  }

 private:
  oms::OrderWorkingStore& downstream_;
  oms::ReportDispatcher& reports_;
  std::mutex& report_mutex_;
};

}  // namespace

struct TradingRuntime::Impl {
  Impl(riskgate::RiskConfigKvClient& config_client,
       const riskgate::RiskConfig& initial_config,
       oms::IdempotencyStore& idempotency_store,
       raftpd::IdAllocator& order_id_allocator,
       oms::OrderFeeTermsProvider& fee_terms,
       oms::OrderWorkingStore& working_store,
       oms::ReportTransactionSink& report_transaction,
       matchcore::TradeIdRangeAllocator& trade_id_allocator,
       TradingRuntimeOptions options)
      : config_store(config_client, initial_config),
        risk_gateway(config_store, sequencer.input_queue()),
        report_dispatcher(report_transaction,
                          options.report_queue_capacity),
        working_store_bridge(working_store, report_dispatcher,
                             report_mutex),
        matchcore_sink(risk_gateway),
        idempotency(idempotency_store, order_id_allocator),
        order_pipeline(
            idempotency, pending_risk,
            [this](const trading::RiskOrderRequest& request) {
              return risk_gateway.Submit(request);
            },
            fee_terms, working_store_bridge, matchcore_sink),
        feed_bridge(feed_bus,
                    {.mode = options.feed_transport}),
        risk_event_sink(risk_gateway),
        oms_event_sink(report_dispatcher, trade_volume_mutex,
                       matchcore_trade_qty),
        feed_cursor(std::make_unique<FeedBus::ConsumerCursor>(feed_bus)) {
    queues.fill(nullptr);
    for (std::size_t index = 0; index < kMatchShardCount; ++index) {
      shards[index] = std::make_unique<MatchShard>(
          sequencer.ShardQueue(index));
      queues[index] = &shards[index]->output_queue();
    }
    egress = std::make_unique<matchcore::EgressRouter>(
        queues, trade_id_allocator, feed_bridge, risk_event_sink,
        oms_event_sink, 1, kTradeIdBlockSize);
  }

  bool BeginSubmission() {
    std::lock_guard lock(submission_mutex);
    if (!accepting.load(std::memory_order_acquire)) {
      return false;
    }
    ++outstanding_submissions;
    return true;
  }

  void EndSubmission() {
    {
      std::lock_guard lock(submission_mutex);
      --outstanding_submissions;
    }
    submissions_empty.notify_all();
  }

  bool Start() {
    std::lock_guard lifecycle_lock(lifecycle_mutex);
    if (started || stopped) {
      return false;
    }
    started = true;

    if (!feed_bridge.Start()) {
      started = false;
      return false;
    }

    // 先启动下游消费者，最后开放风控和外部接单入口。
    feed_thread = std::jthread(
        [this](std::stop_token stop_token) { RunFeed(stop_token); });
    report_thread = std::jthread(
        [this](std::stop_token stop_token) { RunReports(stop_token); });
    for (std::size_t index = 0; index < kMatchShardCount; ++index) {
      shard_threads[index] = std::jthread(
          [this, index](std::stop_token stop_token) {
            shards[index]->Run(stop_token);
          });
    }
    egress_thread = std::jthread(
        [this](std::stop_token stop_token) {
          egress->Run(stop_token);
        });
    sequencer_thread = std::jthread(
        [this](std::stop_token stop_token) {
          sequencer.Run(stop_token);
        });
    decision_thread = std::jthread(
        [this](std::stop_token stop_token) {
          RunRiskDecisions(stop_token);
        });

    if (!risk_gateway.Start()) {
      throw std::runtime_error("RiskGate 启动失败");
    }

    accepting.store(true, std::memory_order_release);
    return true;
  }

  void Shutdown() {
    std::lock_guard lifecycle_lock(lifecycle_mutex);
    if (!started || stopped) {
      return;
    }

    // 先等订单协程结束，再依次排空定序、撮合、回报和行情队列。
    {
      std::unique_lock lock(submission_mutex);
      accepting.store(false, std::memory_order_release);
      submissions_empty.wait(
          lock, [this] { return outstanding_submissions == 0; });
    }

    decision_thread.request_stop();
    decision_thread.join();

    sequencer_thread.request_stop();
    sequencer_thread.join();
    while (sequencer.DispatchBatch(kBatchSize) != 0) {
    }

    for (std::jthread& worker : shard_threads) {
      worker.request_stop();
    }
    for (std::jthread& worker : shard_threads) {
      worker.join();
    }
    // 定序器已把命令放入 shard 通道，线程停止后仍需补处理残留命令。
    for (const std::unique_ptr<MatchShard>& shard : shards) {
      while (shard->ProcessAvailable(kBatchSize) != 0) {
      }
    }

    egress_thread.request_stop();
    egress_thread.join();

    // Egress 已停止生产，关闭桥接并排空网络接收线程。
    feed_bridge.Close();

    risk_gateway.Stop();

    report_thread.request_stop();
    report_thread.join();

    feed_thread.join();

    {
      std::lock_guard lock(task_mutex);
      submission_tasks.clear();
    }

    stopped = true;
    accepting.store(false, std::memory_order_release);
  }

  void RunRiskDecisions(std::stop_token stop_token) {
    std::vector<trading::RiskDecision> decisions;
    const auto process = [this, &decisions] {
      const std::size_t count =
          risk_gateway.PopDecisions(decisions, kBatchSize);
      for (const trading::RiskDecision& decision : decisions) {
        risk_decisions.fetch_add(1, std::memory_order_relaxed);
        // 风控结果在回调线程直接恢复对应 OMS 协程。
        const oms::RiskCompletionStatus status =
            pending_risk.Complete(decision);
        // 先于协程挂起到达的结果会存储待取，同样属于成功完成。
        if (status == oms::RiskCompletionStatus::kResumed ||
            status == oms::RiskCompletionStatus::kStored) {
          risk_completions.fetch_add(1, std::memory_order_relaxed);
        } else {
          risk_completion_failures.fetch_add(
              1, std::memory_order_relaxed);
        }
      }
      return count;
    };

    while (!stop_token.stop_requested()) {
      if (process() == 0) {
        std::this_thread::yield();
      }
    }
    while (process() != 0) {
    }
  }

  raftproxy::Task<void> RunSubmission(
      oms::OrderSubmitRequest request,
      std::shared_ptr<SubmissionState> state) {
    try {
      state->promise.set_value(
          co_await order_pipeline.Submit(std::move(request)));
    } catch (...) {
      state->promise.set_exception(std::current_exception());
    }
    EndSubmission();
  }

  void RunReports(std::stop_token stop_token) {
    while (const std::optional<trading::MatchEvent> event =
               report_dispatcher.WaitPop(stop_token)) {
      oms_reports.fetch_add(1, std::memory_order_relaxed);
      oms::ReportDispatchStatus status =
          oms::ReportDispatchStatus::kInvalidEvent;
      try {
        // 注册与派发共用同一把锁，保护非线程安全的订单状态表。
        std::lock_guard lock(report_mutex);
        status = report_dispatcher.Dispatch(*event);
      } catch (...) {
        oms_dispatch_failures.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      if (status != oms::ReportDispatchStatus::kApplied &&
          status != oms::ReportDispatchStatus::kDuplicate &&
          status != oms::ReportDispatchStatus::kIgnored) {
        oms_dispatch_failures.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

  void RunFeed(std::stop_token stop_token) {
    static_cast<void>(stop_token);
    while (true) {
      trading::MarketFeedFrame frame;
      const feedhub::BroadcastReadStatus status =
          feed_cursor->TryRead(frame);
      if (status == feedhub::BroadcastReadStatus::kRead) {
        ProcessFrame(frame);
        continue;
      }
      if (status == feedhub::BroadcastReadStatus::kOverrun) {
        feed_overruns.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      if (feed_bridge.IsClosed()) {
        break;
      }
      std::this_thread::yield();
    }
  }

  void ProcessFrame(const trading::MarketFeedFrame& frame) {
    feed_frames.fetch_add(1, std::memory_order_relaxed);
    last_feed_seq_num.store(frame.feed_seq_num,
                            std::memory_order_relaxed);
    if (gap_detector.OnSequence(frame.feed_seq_num) ==
        feedhub::GapStatus::kGapDetected) {
      feed_gaps.fetch_add(1, std::memory_order_relaxed);
    }

    std::lock_guard lock(feed_mutex);
    // Egress 已统一分配行情序号，这里只转换为 FeedHub 的盘口和 K 线更新。
    if (frame.frame_type ==
        trading::MarketFeedFrameType::kL2LevelUpdate) {
      std::unique_ptr<feedhub::L2OrderBook>& book =
          l2_books[frame.symbol_id];
      if (book == nullptr) {
        book = std::make_unique<feedhub::L2OrderBook>(frame.symbol_id);
      }
      const trading::Qty qty =
          (frame.flags & trading::kMarketFeedFlagDelete) != 0
              ? 0
              : frame.qty;
      static_cast<void>(book->ApplyDelta(
          {
              .symbol_id = frame.symbol_id,
              .side = frame.side,
              .price = frame.price,
              .new_total_qty = qty,
              .new_order_count = qty == 0 ? 0U : 1U,
          },
          frame.feed_seq_num, frame.timestamp_ns));
      return;
    }

    if (frame.frame_type == trading::MarketFeedFrameType::kTrade) {
      feed_trades.fetch_add(1, std::memory_order_relaxed);
      {
        std::lock_guard lock(trade_volume_mutex);
        feedhub_trade_qty[frame.symbol_id] += frame.qty;
      }
      std::unique_ptr<feedhub::BarAggregator>& bars =
          bar_aggregators[frame.symbol_id];
      if (bars == nullptr) {
        bars = std::make_unique<feedhub::BarAggregator>(
            frame.symbol_id, std::initializer_list<feedhub::BarPeriod>{
                                 feedhub::BarPeriod::k1s});
      }
      static_cast<void>(bars->OnTrade({
          .symbol_id = frame.symbol_id,
          .timestamp_ns = frame.timestamp_ns,
          .price = frame.price,
          .qty = frame.qty,
      }));
    }
  }

  TradingRuntimeStats Stats() const {
    return {
        .risk_decisions =
            risk_decisions.load(std::memory_order_relaxed),
        .risk_completions =
            risk_completions.load(std::memory_order_relaxed),
        .risk_completion_failures =
            risk_completion_failures.load(std::memory_order_relaxed),
        .oms_reports = oms_reports.load(std::memory_order_relaxed),
        .oms_dispatch_failures =
            oms_dispatch_failures.load(std::memory_order_relaxed),
        .feed_frames = feed_frames.load(std::memory_order_relaxed),
        .feed_trades = feed_trades.load(std::memory_order_relaxed),
        .feed_gaps = feed_gaps.load(std::memory_order_relaxed),
        .feed_overruns = feed_overruns.load(std::memory_order_relaxed),
        .last_feed_seq_num =
            last_feed_seq_num.load(std::memory_order_relaxed),
    };
  }

  std::optional<feedhub::L2Snapshot> GetL2Snapshot(
      trading::SymbolId symbol_id, std::size_t depth) const {
    std::lock_guard lock(feed_mutex);
    const auto iterator = l2_books.find(symbol_id);
    if (iterator == l2_books.end() || iterator->second == nullptr) {
      return std::nullopt;
    }
    return iterator->second->GetTopN(depth);
  }

  std::optional<TradingRuntimeAuditSnapshot> CaptureAuditSnapshot(
      std::size_t depth) const {
    std::lock_guard lifecycle_lock(lifecycle_mutex);
    if (!stopped || depth == 0 || depth > feedhub::kMaxL2Depth) {
      return std::nullopt;
    }

    TradingRuntimeAuditSnapshot snapshot;
    std::vector<trading::SymbolId> symbols;
    {
      const auto config = config_store.AcquireRead();
      symbols.reserve(config->symbol_limits.size());
      for (const auto& [symbol_id, limit] : config->symbol_limits) {
        static_cast<void>(limit);
        symbols.push_back(symbol_id);
      }
    }

    std::vector<trading::AccountId> accounts;
    {
      std::lock_guard lock(account_ids_mutex);
      accounts.assign(account_ids.begin(), account_ids.end());
    }
    snapshot.risk_accounts.reserve(accounts.size());
    for (const trading::AccountId account_id : accounts) {
      const riskgate::AccountContext* account =
          risk_gateway.FindAccount(account_id);
      if (account == nullptr) {
        return std::nullopt;
      }
      AuditAccountSnapshot account_snapshot{
          .account_id = account_id,
          .available_cash = account->balance.AvailableCash(),
          .frozen_cash = account->balance.FrozenCash(),
          .positions = {},
      };
      for (const trading::SymbolId symbol_id : symbols) {
        account_snapshot.positions.emplace(
            symbol_id,
            AuditPositionSnapshot{
                .available_qty =
                    account->balance.AvailablePosition(symbol_id),
                .frozen_qty =
                    account->balance.FrozenPosition(symbol_id),
            });
      }
      snapshot.risk_accounts.push_back(std::move(account_snapshot));
    }

    {
      std::lock_guard lock(feed_mutex);
      for (const trading::SymbolId symbol_id : symbols) {
        const auto feed_book = l2_books.find(symbol_id);
        if (feed_book != l2_books.end() &&
            feed_book->second != nullptr) {
          snapshot.feedhub_l2.emplace(
              symbol_id, feed_book->second->GetTopN(depth));
        }
      }
    }

    // 停机后订单簿由单线程读取，转换为与 FeedHub 相同的 Top-N 结构。
    for (const trading::SymbolId symbol_id : symbols) {
      const MatchShard::Book* book = nullptr;
      for (const std::unique_ptr<MatchShard>& shard : shards) {
        book = shard->FindBook(symbol_id);
        if (book != nullptr) {
          break;
        }
      }
      if (book == nullptr) {
        continue;
      }
      feedhub::L2Snapshot match_snapshot{
          .symbol_id = symbol_id,
          .last_feed_seq_num = egress->last_feed_seq_num(),
      };
      const std::vector<trading::L2LevelDelta> bids =
          book->ExportL2Snapshot(trading::Side::kBuy, depth);
      const std::vector<trading::L2LevelDelta> asks =
          book->ExportL2Snapshot(trading::Side::kSell, depth);
      match_snapshot.bid_count = bids.size();
      match_snapshot.ask_count = asks.size();
      for (std::size_t index = 0; index < bids.size(); ++index) {
        match_snapshot.bids[index] = {
            .price = bids[index].price,
            .total_qty = bids[index].new_total_qty,
            .order_count = bids[index].new_order_count,
        };
      }
      for (std::size_t index = 0; index < asks.size(); ++index) {
        match_snapshot.asks[index] = {
            .price = asks[index].price,
            .total_qty = asks[index].new_total_qty,
            .order_count = asks[index].new_order_count,
        };
      }
      snapshot.matchcore_l2.emplace(symbol_id,
                                    std::move(match_snapshot));
    }

    {
      std::lock_guard lock(trade_volume_mutex);
      snapshot.feedhub_trade_qty = feedhub_trade_qty;
      snapshot.matchcore_trade_qty = matchcore_trade_qty;
    }
    return snapshot;
  }

  riskgate::ConfigKvStore config_store;
  Sequencer sequencer;
  RiskGateway risk_gateway;
  std::mutex report_mutex;
  oms::ReportDispatcher report_dispatcher;
  RuntimeWorkingStore working_store_bridge;
  RuntimeMatchCoreSink matchcore_sink;
  oms::IdempotencyGuard idempotency;
  oms::PendingRiskTable pending_risk;
  oms::OrderCoroPipeline order_pipeline;

  FeedBus feed_bus;
  FeedBridge feed_bridge;
  riskgate::MatchCoreEventAdapter risk_event_sink;
  mutable std::mutex trade_volume_mutex;
  std::map<trading::SymbolId, trading::Qty> feedhub_trade_qty;
  std::map<trading::SymbolId, trading::Qty> matchcore_trade_qty;
  RuntimeOmsEventSink oms_event_sink;
  std::unique_ptr<FeedBus::ConsumerCursor> feed_cursor;

  std::array<std::unique_ptr<MatchShard>, kMatchShardCount> shards;
  std::array<matchcore::EgressQueue*, kMatchShardCount> queues;
  std::unique_ptr<matchcore::EgressRouter> egress;

  mutable std::mutex feed_mutex;
  std::unordered_map<trading::SymbolId,
                     std::unique_ptr<feedhub::L2OrderBook>>
      l2_books;
  std::unordered_map<trading::SymbolId,
                     std::unique_ptr<feedhub::BarAggregator>>
      bar_aggregators;
  feedhub::GapDetector gap_detector{1};

  mutable std::mutex lifecycle_mutex;
  std::mutex submission_mutex;
  std::mutex task_mutex;
  mutable std::mutex account_ids_mutex;
  std::unordered_set<trading::AccountId> account_ids;
  std::condition_variable submissions_empty;
  std::atomic<bool> accepting{false};
  std::size_t outstanding_submissions{0};
  std::vector<std::unique_ptr<raftproxy::Task<void>>> submission_tasks;
  bool started{false};
  bool stopped{false};

  std::jthread feed_thread;
  std::jthread report_thread;
  std::array<std::jthread, kMatchShardCount> shard_threads;
  std::jthread egress_thread;
  std::jthread sequencer_thread;
  std::jthread decision_thread;

  std::atomic<std::uint64_t> risk_decisions{0};
  std::atomic<std::uint64_t> risk_completions{0};
  std::atomic<std::uint64_t> risk_completion_failures{0};
  std::atomic<std::uint64_t> oms_reports{0};
  std::atomic<std::uint64_t> oms_dispatch_failures{0};
  std::atomic<std::uint64_t> feed_frames{0};
  std::atomic<std::uint64_t> feed_trades{0};
  std::atomic<std::uint64_t> feed_gaps{0};
  std::atomic<std::uint64_t> feed_overruns{0};
  std::atomic<trading::SeqNum> last_feed_seq_num{0};
};

TradingRuntime::TradingRuntime(
    riskgate::RiskConfigKvClient& config_client,
    const riskgate::RiskConfig& initial_config,
    oms::IdempotencyStore& idempotency_store,
    raftpd::IdAllocator& order_id_allocator,
    oms::OrderFeeTermsProvider& fee_terms,
    oms::OrderWorkingStore& working_store,
    oms::ReportTransactionSink& report_transaction,
    matchcore::TradeIdRangeAllocator& trade_id_allocator,
    TradingRuntimeOptions options)
    : impl_(std::make_unique<Impl>(
          config_client, initial_config, idempotency_store,
          order_id_allocator, fee_terms, working_store,
          report_transaction, trade_id_allocator, options)) {}

TradingRuntime::~TradingRuntime() { Shutdown(); }

bool TradingRuntime::RegisterAccount(
    trading::AccountId account_id, std::int64_t available_cash) {
  if (!impl_->risk_gateway.RegisterAccount(account_id, available_cash)) {
    return false;
  }
  std::lock_guard lock(impl_->account_ids_mutex);
  impl_->account_ids.insert(account_id);
  return true;
}

bool TradingRuntime::SetAvailablePosition(
    trading::AccountId account_id, trading::SymbolId symbol_id,
    trading::Qty available_qty) {
  return impl_->risk_gateway.SetAvailablePosition(
      account_id, symbol_id, available_qty);
}

bool TradingRuntime::Start() { return impl_->Start(); }

bool TradingRuntime::UpdateRiskConfig(
    const riskgate::RiskConfig& config) {
  return impl_->config_store.Update(config);
}

void TradingRuntime::Shutdown() { impl_->Shutdown(); }

bool TradingRuntime::IsRunning() const noexcept {
  return impl_->accepting.load(std::memory_order_acquire);
}

std::future<oms::OrderPipelineResult> TradingRuntime::Submit(
    oms::OrderSubmitRequest request) {
  if (!impl_->BeginSubmission()) {
    oms::OrderPipelineResult rejected;
    rejected.status = oms::OrderPipelineStatus::kPublishError;
    rejected.order_id = request.command.order_id;
    std::promise<oms::OrderPipelineResult> promise;
    std::future<oms::OrderPipelineResult> future = promise.get_future();
    promise.set_value(rejected);
    return future;
  }

  auto state = std::make_shared<SubmissionState>();
  std::future<oms::OrderPipelineResult> future =
      state->promise.get_future();
  auto task = std::make_unique<raftproxy::Task<void>>(
      impl_->RunSubmission(std::move(request), state));
  raftproxy::Task<void>* task_pointer = task.get();
  {
    std::lock_guard lock(impl_->task_mutex);
    impl_->submission_tasks.push_back(std::move(task));
  }
  task_pointer->Resume();
  return future;
}

TradingRuntimeStats TradingRuntime::Stats() const noexcept {
  return impl_->Stats();
}

std::optional<feedhub::L2Snapshot> TradingRuntime::GetL2Snapshot(
    trading::SymbolId symbol_id, std::size_t depth) const {
  return impl_->GetL2Snapshot(symbol_id, depth);
}

std::optional<TradingRuntimeAuditSnapshot>
TradingRuntime::CaptureAuditSnapshot(std::size_t depth) const {
  return impl_->CaptureAuditSnapshot(depth);
}

}  // namespace tradebridge
