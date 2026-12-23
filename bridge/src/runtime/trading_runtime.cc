#include "tradebridge/runtime/trading_runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <iostream>
#include <limits>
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

#include "event_bus/shm_channel.h"
#include "event_bus/shm_journal.h"
#include "feedhub/aggregator/bar_aggregator.h"
#include "feedhub/protocol/gap_detector.h"
#include "matchcore/engine/matching_shard.h"
#include "matchcore/engine/sequencer.h"
#include "matchcore/session/trading_session_fsm.h"
#include "omsledger/integration/matchcore_event_adapter.h"
#include "omsledger/storage/async_persistence_worker.h"
#include "raftpd/metadata/id_allocator.h"
#include "riskgate/gateway/matchcore_event_adapter.h"
#include "riskgate/gateway/risk_gateway.h"
#include "trading_common/events.h"

#if TRADEBRIDGE_ENABLE_TELEMETRY
#include <sched.h>

#include "telemetry/clock.h"
#include "telemetry/latency_histogram_set.h"
#include "telemetry/latency_tracker.h"
#include "telemetry/metrics_registry.h"
#include "telemetry/thread_affinity.h"
#endif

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

#if TRADEBRIDGE_ENABLE_TELEMETRY
constexpr std::size_t kSnapshotWorkerIndex = 0;
constexpr std::size_t kFeedWorkerIndex = 1;
constexpr std::size_t kReportWorkerIndex = 2;
constexpr std::size_t kMatchShardWorkerIndex = 3;
constexpr std::size_t kEgressWorkerIndex =
    kMatchShardWorkerIndex + kMatchShardCount;
constexpr std::size_t kSequencerWorkerIndex = kEgressWorkerIndex + 1;
constexpr std::size_t kRiskDecisionWorkerIndex =
    kSequencerWorkerIndex + 1;

std::mutex worker_tuning_log_mutex;

int ResolveWorkerCore(int base_core_id, std::size_t worker_index) {
  // 按当前进程可用 CPU 的环形顺序分配，避免受限 CPU 集导致绑核失败。
  cpu_set_t affinity;
  CPU_ZERO(&affinity);
  if (sched_getaffinity(0, sizeof(affinity), &affinity) == 0) {
    const int cpu_count = CPU_COUNT(&affinity);
    if (cpu_count > 0) {
      std::size_t first_available = 0;
      std::size_t available_index = 0;
      for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &affinity)) {
          continue;
        }
        if (cpu >= base_core_id) {
          first_available = available_index;
          break;
        }
        ++available_index;
      }
      if (available_index == static_cast<std::size_t>(cpu_count)) {
        first_available = 0;
      }

      const std::size_t target_index =
          (first_available + worker_index %
                                   static_cast<std::size_t>(cpu_count)) %
          static_cast<std::size_t>(cpu_count);
      std::size_t current_index = 0;
      for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &affinity)) {
          continue;
        }
        if (current_index == target_index) {
          return cpu;
        }
        ++current_index;
      }
    }
  }

  const unsigned int hardware_threads =
      std::thread::hardware_concurrency();
  const std::size_t cpu_count =
      hardware_threads == 0 ? 1 : hardware_threads;
  return static_cast<int>(
      (static_cast<std::size_t>(base_core_id) +
       worker_index % cpu_count) %
      cpu_count);
}

void ApplyWorkerThreadTuning(
    const TelemetryRuntimeOptions& options,
    std::size_t worker_index) {
  if (!(options.pin_threads && options.base_core_id >= 0) &&
      options.realtime_priority <= 0) {
    return;
  }
  // 调优接口会分段写 stderr，串行调用可保持降级日志完整。
  std::lock_guard lock(worker_tuning_log_mutex);
  if (options.pin_threads && options.base_core_id >= 0) {
    static_cast<void>(telemetry::PinCurrentThread(
        ResolveWorkerCore(options.base_core_id, worker_index),
        &std::cerr));
  }
  if (options.realtime_priority > 0) {
    static_cast<void>(telemetry::SetRealtimePriority(
        options.realtime_priority, &std::cerr));
  }
}

std::unique_ptr<telemetry::LatencyTracker> MakeLatencyTracker(
    const TelemetryRuntimeOptions& options) {
  if (!options.enable_latency_tracking) {
    return nullptr;
  }
  if (options.use_rdtsc) {
    if (const std::optional<telemetry::TscCalibration> calibration =
            telemetry::CalibrateTsc();
        calibration.has_value() && calibration->valid()) {
      return std::make_unique<telemetry::LatencyTracker>(*calibration);
    }
  }
  return std::make_unique<telemetry::LatencyTracker>();
}

FeedBridgeOptions MakeFeedBridgeOptions(
    FeedBridgeMode mode, telemetry::MetricsRegistry* metrics) noexcept {
  FeedBridgeOptions options{.mode = mode};
  if (metrics != nullptr) {
    options.telemetry_hooks = {
        .context = metrics,
        .on_event =
            [](void* context) {
              static_cast<telemetry::MetricsRegistry*>(context)
                  ->RecordEvent(telemetry::MetricsModule::kFeedHub);
            },
        .on_backpressure =
            [](void* context) {
              static_cast<telemetry::MetricsRegistry*>(context)
                  ->RecordBackpressure(
                      telemetry::MetricsModule::kFeedHub);
            },
        .on_queue_depth =
            [](void* context, std::size_t depth) {
              static_cast<telemetry::MetricsRegistry*>(context)
                  ->SetQueueDepth(telemetry::MetricsModule::kFeedHub,
                                  depth);
            },
    };
  }
  return options;
}

class RiskTimestampTable {
 public:
  void Store(std::uint64_t req_id, std::uint64_t ts_risk_ns) {
    if (req_id == 0 || ts_risk_ns == 0) {
      return;
    }
    std::lock_guard lock(mutex_);
    timestamps_.insert_or_assign(req_id, ts_risk_ns);
  }

  std::uint64_t Take(std::uint64_t req_id) {
    std::lock_guard lock(mutex_);
    const auto it = timestamps_.find(req_id);
    if (it == timestamps_.end()) {
      return 0;
    }
    const std::uint64_t ts = it->second;
    timestamps_.erase(it);
    return ts;
  }

  void Erase(std::uint64_t req_id) {
    std::lock_guard lock(mutex_);
    timestamps_.erase(req_id);
  }

 private:
  std::mutex mutex_;
  std::unordered_map<std::uint64_t, std::uint64_t> timestamps_;
};
#endif

std::unique_ptr<matchcore::AsyncSnapshotWriter> MakeSnapshotWriter(
    matchcore::SnapshotBackend* backend, std::size_t interval) {
  if ((backend == nullptr) != (interval == 0)) {
    throw std::invalid_argument(
        "撮合快照后端与间隔必须同时设置");
  }
  if (backend == nullptr) {
    return nullptr;
  }
  return std::make_unique<matchcore::AsyncSnapshotWriter>(*backend);
}

std::unique_ptr<event_bus::ShmJournal> MakeFastJournal(
    PersistenceMode mode, const FastJournalRuntimeOptions& options) {
  if (mode != PersistenceMode::kFastJournal) {
    return nullptr;
  }
  if (options.name.empty()) {
    throw std::invalid_argument("Fast-Journal 名称不能为空");
  }
  const std::optional<event_bus::ShmJournalLayout> layout =
      event_bus::ShmJournalLayout::Create(
          event_bus::kShmSlotSize<oms::WorkingOrderCommit>,
          options.capacity);
  if (!layout.has_value()) {
    throw std::invalid_argument("Fast-Journal 容量或槽位布局非法");
  }

  std::string open_error;
  if (auto journal =
          event_bus::ShmJournal::Open(options.name, &open_error)) {
    if (journal->layout().slot_size() != layout->slot_size()) {
      throw std::runtime_error("Fast-Journal 现有槽位布局不兼容");
    }
    return journal;
  }

  std::string create_error;
  auto journal =
      event_bus::ShmJournal::Create(options.name, *layout, &create_error);
  if (journal == nullptr) {
    throw std::runtime_error(
        "Fast-Journal 打开或创建失败: " + open_error + "; " +
        create_error);
  }
  return journal;
}

std::uint64_t FastJournalInitialSequence(
    const event_bus::ShmJournal* journal) noexcept {
  if (journal == nullptr) {
    return 0;
  }
  const std::uint64_t published = journal->write_seq();
  const std::uint64_t capacity = journal->layout().capacity();
  // 重启后只重放仍保留在环内的完整窗口，由幂等存储跳过已落盘订单。
  return published > capacity ? published - capacity : 0;
}

class RuntimeMatchCoreSink final : public oms::MatchCoreCommandSink {
 public:
  explicit RuntimeMatchCoreSink(
      RiskGateway& risk_gateway
#if TRADEBRIDGE_ENABLE_TELEMETRY
      ,
      RiskTimestampTable* risk_timestamps = nullptr
#endif
      )
      : risk_gateway_(risk_gateway)
#if TRADEBRIDGE_ENABLE_TELEMETRY
        ,
        risk_timestamps_(risk_timestamps)
#endif
  {}

  bool Publish(const trading::OrderCommand& command) override {
#if TRADEBRIDGE_ENABLE_TELEMETRY
    if (risk_timestamps_ != nullptr && command.meta.ts_risk_ns == 0) {
      if (const std::uint64_t ts_risk_ns =
              risk_timestamps_->Take(command.req_id);
          ts_risk_ns != 0) {
        trading::OrderCommand stamped = command;
        stamped.meta.ts_risk_ns = ts_risk_ns;
        return risk_gateway_.PublishToMatchCore(stamped);
      }
    }
#endif
    return risk_gateway_.PublishToMatchCore(command);
  }

 private:
  RiskGateway& risk_gateway_;
#if TRADEBRIDGE_ENABLE_TELEMETRY
  RiskTimestampTable* risk_timestamps_{nullptr};
#endif
};

class RuntimeOmsEventSink final : public matchcore::MatchEventSink {
 public:
  RuntimeOmsEventSink(
      oms::ReportDispatcher& reports,
      std::mutex& trade_mutex,
      std::map<trading::SymbolId, trading::Qty>& trade_qty
#if TRADEBRIDGE_ENABLE_TELEMETRY
      ,
      const std::atomic<std::size_t>& pending_submissions,
      telemetry::MetricsRegistry* metrics = nullptr
#endif
      )
      : reports_(reports),
        trade_mutex_(trade_mutex),
        trade_qty_(trade_qty)
#if TRADEBRIDGE_ENABLE_TELEMETRY
        ,
        pending_submissions_(pending_submissions),
        metrics_(metrics)
#endif
  {}

  void PublishMatchEvent(const trading::MatchEvent& event) override {
    if (const auto* trade =
            std::get_if<trading::TradeEvent>(&event)) {
      std::lock_guard lock(trade_mutex_);
      trade_qty_[trade->symbol_id] += trade->exec_qty;
    }
    const std::uint64_t backpressure =
        reports_.EnqueueCountingBackpressure(event);
#if TRADEBRIDGE_ENABLE_TELEMETRY
    if (metrics_ != nullptr) {
      if (backpressure > 0) {
        metrics_->RecordBackpressure(
            telemetry::MetricsModule::kOms, backpressure);
      }
      metrics_->SetQueueDepth(
          telemetry::MetricsModule::kOms,
          pending_submissions_.load(std::memory_order_relaxed) +
              reports_.size());
    }
#else
    static_cast<void>(backpressure);
#endif
  }

 private:
  oms::ReportDispatcher& reports_;
  std::mutex& trade_mutex_;
  std::map<trading::SymbolId, trading::Qty>& trade_qty_;
#if TRADEBRIDGE_ENABLE_TELEMETRY
  const std::atomic<std::size_t>& pending_submissions_;
  telemetry::MetricsRegistry* metrics_{nullptr};
#endif
};

class RuntimeWorkingStore final : public oms::OrderWorkingStore {
 public:
  RuntimeWorkingStore(oms::OrderWorkingStore& downstream,
                      oms::ReportDispatcher& reports,
                      std::mutex& report_mutex,
                      event_bus::ShmPublisher<
                          oms::WorkingOrderCommit>* journal
#if TRADEBRIDGE_ENABLE_TELEMETRY
                      ,
                      telemetry::MetricsRegistry* metrics = nullptr
#endif
                      )
      : downstream_(downstream),
        reports_(reports),
        report_mutex_(report_mutex),
        journal_(journal)
#if TRADEBRIDGE_ENABLE_TELEMETRY
        ,
        metrics_(metrics)
#endif
  {}

  raftproxy::Task<oms::OrderCommitStatus> CommitWorking(
      const oms::WorkingOrderCommit& commit) override {
    oms::OrderCommitStatus status =
        oms::OrderCommitStatus::kCommitted;
    if (journal_ != nullptr) {
      // Fast-Journal 只等待本地定序日志发布，存储落盘由后台消费者推进。
      if (!journal_->TryPush(commit)) {
        working_journal_append_failures_.fetch_add(
            1, std::memory_order_relaxed);
#if TRADEBRIDGE_ENABLE_TELEMETRY
        if (metrics_ != nullptr) {
          metrics_->RecordBackpressure(
              telemetry::MetricsModule::kOms);
        }
#endif
        co_return oms::OrderCommitStatus::kError;
      }
      working_journal_appends_.fetch_add(
          1, std::memory_order_relaxed);
    } else {
      // Strong-Sync 先完成持久化，再登记内存状态。
      status = co_await downstream_.CommitWorking(commit);
    }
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

  std::uint64_t working_journal_appends() const noexcept {
    return working_journal_appends_.load(std::memory_order_relaxed);
  }

  std::uint64_t working_journal_append_failures() const noexcept {
    return working_journal_append_failures_.load(
        std::memory_order_relaxed);
  }

 private:
  oms::OrderWorkingStore& downstream_;
  oms::ReportDispatcher& reports_;
  std::mutex& report_mutex_;
  event_bus::ShmPublisher<oms::WorkingOrderCommit>* journal_;
#if TRADEBRIDGE_ENABLE_TELEMETRY
  telemetry::MetricsRegistry* metrics_{nullptr};
#endif
  std::atomic<std::uint64_t> working_journal_appends_{0};
  std::atomic<std::uint64_t> working_journal_append_failures_{0};
};

class CallAuctionWaiter {
 public:
  std::uint64_t Allocate() {
    std::lock_guard lock(mutex_);
    return next_id_++;
  }

  void Complete(std::uint64_t control_id,
                const matchcore::CallAuctionResult& result) {
    {
      std::lock_guard lock(mutex_);
      results_.insert_or_assign(control_id, result);
    }
    completed_.notify_all();
  }

  matchcore::CallAuctionResult Wait(std::uint64_t control_id) {
    std::unique_lock lock(mutex_);
    completed_.wait(lock, [this, control_id] {
      return results_.contains(control_id);
    });
    const auto result = results_.find(control_id);
    matchcore::CallAuctionResult value = result->second;
    results_.erase(result);
    return value;
  }

 private:
  std::mutex mutex_;
  std::condition_variable completed_;
  std::unordered_map<std::uint64_t,
                     matchcore::CallAuctionResult>
      results_;
  std::uint64_t next_id_{1};
};

}  // namespace

struct TradingRuntime::Impl {
  struct Core {
    Core(riskgate::ConfigKvStore& config_store,
         oms::IdempotencyGuard& idempotency,
         oms::PendingRiskTable& pending_risk,
         oms::OrderFeeTermsProvider& fee_terms,
         oms::OrderWorkingStore& working_store,
         FeedBridge& feed_bridge, RuntimeOmsEventSink& oms_event_sink,
         matchcore::TradeIdRangeAllocator& trade_id_allocator,
         trading::SeqNum first_order_seq_num,
         trading::SeqNum first_feed_seq_num,
         matchcore::SnapshotPersistenceSink* persistence,
         std::size_t snapshot_interval,
         trading::SessionPhase initial_session_phase,
         CallAuctionWaiter& call_auction_waiter
#if TRADEBRIDGE_ENABLE_TELEMETRY
         ,
         RiskTimestampTable* risk_timestamps = nullptr
#endif
         )
        : sequencer(first_order_seq_num),
          risk_gateway(config_store, sequencer.input_queue()),
          matchcore_sink(risk_gateway
#if TRADEBRIDGE_ENABLE_TELEMETRY
                         ,
                         risk_timestamps
#endif
                         ),
          order_pipeline(
              idempotency, pending_risk,
              [this](const trading::RiskOrderRequest& request) {
                return risk_gateway.Submit(request);
              },
              fee_terms, working_store, matchcore_sink),
          risk_event_sink(risk_gateway) {
      queues.fill(nullptr);
      for (std::size_t index = 0; index < kMatchShardCount; ++index) {
        shards[index] = std::make_unique<MatchShard>(
            sequencer.ShardQueue(index),
            trading::SpinWaitPolicy::kTiered,
            initial_session_phase);
        shards[index]->SetCallAuctionCompletionSink(
            [&call_auction_waiter](
                std::uint64_t control_id,
                const matchcore::CallAuctionResult& result) {
              call_auction_waiter.Complete(control_id, result);
            });
        queues[index] = &shards[index]->output_queue();
      }
      egress = std::make_unique<matchcore::EgressRouter>(
          queues, trade_id_allocator, feed_bridge, risk_event_sink,
          oms_event_sink, first_feed_seq_num, kTradeIdBlockSize);
      if (persistence != nullptr) {
        for (const std::unique_ptr<MatchShard>& shard : shards) {
          shard->EnablePersistence(
              *persistence, snapshot_interval,
              [this] { return egress->last_feed_seq_num(); });
        }
      }
    }

    Sequencer sequencer;
    RiskGateway risk_gateway;
    RuntimeMatchCoreSink matchcore_sink;
    oms::OrderCoroPipeline order_pipeline;
    riskgate::MatchCoreEventAdapter risk_event_sink;
    std::array<std::unique_ptr<MatchShard>, kMatchShardCount> shards;
    std::array<matchcore::EgressQueue*, kMatchShardCount> queues;
    std::unique_ptr<matchcore::EgressRouter> egress;
  };

  struct RecoveredMatch {
    trading::SymbolId symbol_id{0};
    matchcore::RecoveryResult<kOrderCapacityPerShard> result;
  };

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
        report_dispatcher(report_transaction,
                          options.report_queue_capacity),
        fast_journal(MakeFastJournal(options.persistence_mode,
                                     options.fast_journal)),
        working_order_journal(
            fast_journal == nullptr
                ? nullptr
                : std::make_unique<event_bus::ShmPublisher<
                      oms::WorkingOrderCommit>>(*fast_journal)),
        persistence_worker(
            fast_journal == nullptr
                ? nullptr
                : std::make_unique<oms::AsyncPersistenceWorker>(
                      *fast_journal, working_store,
                      oms::AsyncPersistenceWorkerOptions{
                          .batch_size =
                              options.fast_journal.batch_size,
                          .max_batch_attempts =
                              options.fast_journal.max_batch_attempts,
                          .poll_interval =
                              options.fast_journal.poll_interval,
                          .retry_delay =
                              options.fast_journal.retry_delay,
                          .initial_sequence =
                              FastJournalInitialSequence(
                                  fast_journal.get()),
                      })),
        working_store_bridge(working_store, report_dispatcher,
                             report_mutex,
                             working_order_journal.get()
#if TRADEBRIDGE_ENABLE_TELEMETRY
                             ,
                             options.telemetry.metrics
#endif
                             ),
        idempotency(idempotency_store, order_id_allocator),
        pending_risk(),
#if TRADEBRIDGE_ENABLE_TELEMETRY
        telemetry_options(options.telemetry),
        latency_tracker_(MakeLatencyTracker(options.telemetry)),
        metrics_(options.telemetry.metrics),
        feed_bridge(feed_bus, MakeFeedBridgeOptions(
                                  options.feed_transport, metrics_)),
#else
        feed_bridge(feed_bus,
                    {.mode = options.feed_transport}),
#endif
        oms_event_sink(report_dispatcher, trade_volume_mutex,
                       matchcore_trade_qty
#if TRADEBRIDGE_ENABLE_TELEMETRY
                       ,
                       pending_submissions,
                       options.telemetry.metrics
#endif
                       ),
        feed_cursor(std::make_unique<FeedBus::ConsumerCursor>(feed_bus)),
        trade_id_allocator_(trade_id_allocator),
        fee_terms_(fee_terms),
        match_snapshot_interval(options.match_snapshot_interval),
        snapshot_writer(MakeSnapshotWriter(
            options.match_snapshot_backend,
            options.match_snapshot_interval)),
        call_auction_waiter(),
        session_fsm(options.initial_session_phase),
        core(std::make_unique<Core>(
            config_store, idempotency, pending_risk, fee_terms,
            working_store_bridge, feed_bridge, oms_event_sink,
            trade_id_allocator, options.first_order_seq_num,
            options.first_feed_seq_num, snapshot_writer.get(),
            options.match_snapshot_interval,
            options.initial_session_phase, call_auction_waiter
#if TRADEBRIDGE_ENABLE_TELEMETRY
            ,
            latency_tracker_ != nullptr ? &risk_timestamps_ : nullptr
#endif
            )),
        gap_detector(std::make_unique<feedhub::GapDetector>(
            options.first_feed_seq_num)),
        initial_order_seq_num(options.first_order_seq_num),
        initial_feed_seq_num(options.first_feed_seq_num),
        cursor{
            .next_order_seq_num = options.first_order_seq_num,
            .next_feed_seq_num = options.first_feed_seq_num,
        } {
#if TRADEBRIDGE_ENABLE_TELEMETRY
    InstallCoreTelemetryHooks(*core);
#endif
  }

#if TRADEBRIDGE_ENABLE_TELEMETRY
  void InstallCoreTelemetryHooks(Core& target_core) {
    if (latency_tracker_ == nullptr && metrics_ == nullptr) {
      return;
    }

    riskgate::RiskTelemetryHooks risk_hooks{};
    risk_hooks.context = this;
    risk_hooks.on_decision = [](void* context, std::uint64_t req_id,
                                trading::TraceAndOrderMeta& meta,
                                bool accepted) {
      auto* self = static_cast<Impl*>(context);
      if (self->latency_tracker_ != nullptr) {
        self->latency_tracker_->RecordStage(
            meta, telemetry::Stage::kRisk);
        if (meta.ts_ingress_ns > 0 &&
            meta.ts_risk_ns >= meta.ts_ingress_ns) {
          const std::uint64_t risk_ns =
              meta.ts_risk_ns - meta.ts_ingress_ns;
          {
            std::lock_guard lock(self->latency_histograms_mutex_);
            self->latency_histograms_.Record(
                telemetry::LatencyMetric::kRisk, risk_ns);
          }
          if (self->metrics_ != nullptr) {
            self->metrics_->RecordLatency(
                telemetry::MetricsLatency::kRisk, risk_ns);
          }
        }
        if (accepted && meta.ts_risk_ns > 0) {
          self->risk_timestamps_.Store(req_id, meta.ts_risk_ns);
        }
      }
      if (self->metrics_ != nullptr) {
        self->metrics_->RecordEvent(
            telemetry::MetricsModule::kRiskGate);
        self->metrics_->RecordRiskDecision(accepted);
      }
    };
    if (metrics_ != nullptr) {
      risk_hooks.on_backpressure = [](void* context) {
        static_cast<Impl*>(context)->metrics_->RecordBackpressure(
            telemetry::MetricsModule::kRiskGate);
      };
      risk_hooks.on_queue_depth = [](void* context,
                                     std::size_t depth) {
        static_cast<Impl*>(context)->metrics_->SetQueueDepth(
            telemetry::MetricsModule::kRiskGate, depth);
      };
    }
    target_core.risk_gateway.SetTelemetryHooks(risk_hooks);

    matchcore::MatchTelemetryHooks match_hooks{};
    match_hooks.context = this;
    match_hooks.on_event = [](void* context,
                              trading::TraceAndOrderMeta& meta) {
      auto* self = static_cast<Impl*>(context);
      if (self->latency_tracker_ != nullptr) {
        self->latency_tracker_->RecordStage(
            meta, telemetry::Stage::kMatch);
        if (meta.ts_risk_ns > 0 &&
            meta.ts_match_ns >= meta.ts_risk_ns) {
          const std::uint64_t match_ns =
              meta.ts_match_ns - meta.ts_risk_ns;
          {
            std::lock_guard lock(self->latency_histograms_mutex_);
            self->latency_histograms_.Record(
                telemetry::LatencyMetric::kMatch, match_ns);
          }
          if (self->metrics_ != nullptr) {
            self->metrics_->RecordLatency(
                telemetry::MetricsLatency::kMatch, match_ns);
          }
        }
      }
      if (self->metrics_ != nullptr) {
        self->metrics_->RecordEvent(
            telemetry::MetricsModule::kMatchCore);
      }
    };
    if (metrics_ != nullptr) {
      match_hooks.on_backpressure = [](void* context) {
        static_cast<Impl*>(context)->metrics_->RecordBackpressure(
            telemetry::MetricsModule::kMatchCore);
      };
      match_hooks.on_queue_depth = [](void* context,
                                      std::size_t depth) {
        static_cast<Impl*>(context)->metrics_->SetQueueDepth(
            telemetry::MetricsModule::kMatchCore, depth);
      };
    }
    target_core.sequencer.SetTelemetryHooks(match_hooks);
    for (const std::unique_ptr<MatchShard>& shard :
         target_core.shards) {
      shard->SetTelemetryHooks(match_hooks);
    }
  }
#endif

#if TRADEBRIDGE_ENABLE_TELEMETRY
  std::size_t OmsQueueDepth() const noexcept {
    return pending_submissions.load(std::memory_order_relaxed) +
           report_dispatcher.size();
  }
#endif

  bool BeginSubmission() {
    std::lock_guard lock(submission_mutex);
    if (!accepting.load(std::memory_order_acquire)) {
      return false;
    }
    ++outstanding_submissions;
#if TRADEBRIDGE_ENABLE_TELEMETRY
    pending_submissions.fetch_add(1, std::memory_order_relaxed);
#endif
    return true;
  }

  void EndSubmission() {
#if TRADEBRIDGE_ENABLE_TELEMETRY
    pending_submissions.fetch_sub(1, std::memory_order_relaxed);
    if (metrics_ != nullptr) {
      metrics_->SetQueueDepth(
          telemetry::MetricsModule::kOms, OmsQueueDepth());
    }
#endif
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

#if TRADEBRIDGE_ENABLE_TELEMETRY
    if (telemetry_options.lock_memory) {
      // 锁页失败只降级，不阻断运行时启动。
      static_cast<void>(
          telemetry::LockProcessMemory(&std::cerr));
    }
#endif

    if (!feed_bridge.Start()) {
      started = false;
      return false;
    }

    if (persistence_worker != nullptr &&
        !persistence_worker->Start()) {
      feed_bridge.Close();
      started = false;
      return false;
    }

    if (snapshot_writer != nullptr) {
      snapshot_thread = std::jthread(
          [this](std::stop_token stop_token) {
#if TRADEBRIDGE_ENABLE_TELEMETRY
            ApplyWorkerThreadTuning(
                telemetry_options, kSnapshotWorkerIndex);
#endif
            snapshot_writer->Run(stop_token);
          });
    }

    // 先启动下游消费者，最后开放风控和外部接单入口。
    feed_thread = std::jthread(
        [this](std::stop_token stop_token) { RunFeed(stop_token); });
    report_thread = std::jthread(
        [this](std::stop_token stop_token) { RunReports(stop_token); });
    for (std::size_t index = 0; index < kMatchShardCount; ++index) {
      shard_threads[index] = std::jthread(
          [this, index](std::stop_token stop_token) {
#if TRADEBRIDGE_ENABLE_TELEMETRY
            ApplyWorkerThreadTuning(
                telemetry_options,
                kMatchShardWorkerIndex + index);
#endif
            core->shards[index]->Run(stop_token);
          });
    }
    egress_thread = std::jthread(
        [this](std::stop_token stop_token) {
#if TRADEBRIDGE_ENABLE_TELEMETRY
          ApplyWorkerThreadTuning(
              telemetry_options, kEgressWorkerIndex);
#endif
          core->egress->Run(stop_token);
        });
    sequencer_thread = std::jthread(
        [this](std::stop_token stop_token) {
#if TRADEBRIDGE_ENABLE_TELEMETRY
          ApplyWorkerThreadTuning(
              telemetry_options, kSequencerWorkerIndex);
#endif
          core->sequencer.Run(stop_token);
        });
    decision_thread = std::jthread(
        [this](std::stop_token stop_token) {
          RunRiskDecisions(stop_token);
        });

    if (!core->risk_gateway.Start()) {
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

    if (persistence_worker != nullptr) {
      persistence_worker->Stop();
    }

    decision_thread.request_stop();
    decision_thread.join();

    sequencer_thread.request_stop();
    sequencer_thread.join();
    while (core->sequencer.DispatchBatch(kBatchSize) != 0) {
    }

    for (std::jthread& worker : shard_threads) {
      worker.request_stop();
    }
    for (std::jthread& worker : shard_threads) {
      worker.join();
    }
    // 定序器已把命令放入 shard 通道，线程停止后仍需补处理残留命令。
    for (const std::unique_ptr<MatchShard>& shard : core->shards) {
      while (shard->ProcessAvailable(kBatchSize) != 0) {
      }
    }

    if (snapshot_thread.joinable()) {
      snapshot_thread.request_stop();
      snapshot_thread.join();
    }

    egress_thread.request_stop();
    egress_thread.join();

    // Egress 已停止生产，关闭桥接并排空网络接收线程。
    feed_bridge.Close();

    core->risk_gateway.Stop();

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

  bool WaitForPersistence(std::chrono::milliseconds timeout) {
    return persistence_worker == nullptr
               ? true
               : persistence_worker->WaitForDrain(timeout);
  }

  void RunRiskDecisions(std::stop_token stop_token) {
#if TRADEBRIDGE_ENABLE_TELEMETRY
    ApplyWorkerThreadTuning(
        telemetry_options, kRiskDecisionWorkerIndex);
#endif
    std::vector<trading::RiskDecision> decisions;
    const auto process = [this, &decisions] {
      const std::size_t count =
          core->risk_gateway.PopDecisions(decisions, kBatchSize);
      for (const trading::RiskDecision& decision : decisions) {
        risk_decisions.fetch_add(1, std::memory_order_relaxed);
        oms::RiskCompletionStatus status =
            pending_risk.Complete(decision);
        while (status == oms::RiskCompletionStatus::kBackpressured) {
#if TRADEBRIDGE_ENABLE_TELEMETRY
          if (metrics_ != nullptr) {
            metrics_->RecordBackpressure(
                telemetry::MetricsModule::kOms);
          }
#endif
          static_cast<void>(pending_risk.RunCallbacks());
          status = pending_risk.Complete(decision);
        }
        // 先于协程挂起到达的结果会存储待取，同样属于成功完成。
        if (status == oms::RiskCompletionStatus::kQueued ||
            status == oms::RiskCompletionStatus::kStored) {
          risk_completions.fetch_add(1, std::memory_order_relaxed);
        } else {
          risk_completion_failures.fetch_add(
              1, std::memory_order_relaxed);
        }
      }
      // 所有完成结果入队后，由唯一回调线程统一恢复 OMS 协程。
      static_cast<void>(pending_risk.RunCallbacks());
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
#if TRADEBRIDGE_ENABLE_TELEMETRY
    const std::uint64_t req_id = request.command.req_id;
#endif
    try {
      oms::OrderPipelineResult result =
          co_await core->order_pipeline.Submit(std::move(request));
#if TRADEBRIDGE_ENABLE_TELEMETRY
      if (latency_tracker_ != nullptr) {
        if (result.status != oms::OrderPipelineStatus::kAccepted) {
          risk_timestamps_.Erase(req_id);
        }
        latency_tracker_->RecordStage(
            result.meta, telemetry::Stage::kEgress);
        if (result.meta.ts_ingress_ns > 0 &&
            result.meta.ts_egress_ns >= result.meta.ts_ingress_ns) {
          const std::uint64_t e2e_ns =
              result.meta.ts_egress_ns - result.meta.ts_ingress_ns;
          {
            std::lock_guard lock(latency_histograms_mutex_);
            latency_histograms_.Record(
                telemetry::LatencyMetric::kEndToEnd, e2e_ns);
          }
          if (metrics_ != nullptr) {
            metrics_->RecordLatency(
                telemetry::MetricsLatency::kEndToEnd, e2e_ns);
          }
        }
      }
#endif
      state->promise.set_value(std::move(result));
    } catch (...) {
#if TRADEBRIDGE_ENABLE_TELEMETRY
      if (latency_tracker_ != nullptr) {
        risk_timestamps_.Erase(req_id);
      }
#endif
      state->promise.set_exception(std::current_exception());
    }
    EndSubmission();
  }

  void RunReports(std::stop_token stop_token) {
#if TRADEBRIDGE_ENABLE_TELEMETRY
    ApplyWorkerThreadTuning(
        telemetry_options, kReportWorkerIndex);
#endif
    while (const std::optional<trading::MatchEvent> event =
               report_dispatcher.WaitPop(stop_token)) {
      oms_reports.fetch_add(1, std::memory_order_relaxed);
#if TRADEBRIDGE_ENABLE_TELEMETRY
      if (metrics_ != nullptr) {
        metrics_->SetQueueDepth(
            telemetry::MetricsModule::kOms, OmsQueueDepth());
      }
#endif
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
#if TRADEBRIDGE_ENABLE_TELEMETRY
    ApplyWorkerThreadTuning(telemetry_options, kFeedWorkerIndex);
#endif
    static_cast<void>(stop_token);
    while (true) {
      trading::MarketFeedFrame frame;
      const feedhub::BroadcastReadStatus status =
          feed_cursor->TryRead(frame);
      if (status == feedhub::BroadcastReadStatus::kRead) {
        ProcessFrame(frame);
#if TRADEBRIDGE_ENABLE_TELEMETRY
        if (metrics_ != nullptr) {
          const std::uint64_t write_seq = feed_bus.write_seq();
          const std::uint64_t read_seq = feed_cursor->read_seq();
          metrics_->SetQueueDepth(
              telemetry::MetricsModule::kFeedHub,
              write_seq > read_seq ? (write_seq - read_seq) : 0);
        }
#endif
        continue;
      }
      if (status == feedhub::BroadcastReadStatus::kOverrun) {
        feed_overruns.fetch_add(1, std::memory_order_relaxed);
#if TRADEBRIDGE_ENABLE_TELEMETRY
        if (metrics_ != nullptr) {
          metrics_->RecordBackpressure(
              telemetry::MetricsModule::kFeedHub);
        }
#endif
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
    if (gap_detector->OnSequence(frame.feed_seq_num) ==
        feedhub::GapStatus::kGapDetected) {
      feed_gaps.fetch_add(1, std::memory_order_relaxed);
#if TRADEBRIDGE_ENABLE_TELEMETRY
      if (metrics_ != nullptr) {
        metrics_->RecordBackpressure(
            telemetry::MetricsModule::kFeedHub);
      }
#endif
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
      static_cast<void>(book->ApplyDeltaAuthoritative(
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

  bool LoadRecoveredAccounts(
      std::span<const riskgate::AccountInitialState> accounts) {
    std::lock_guard lock(lifecycle_mutex);
    if (started || stopped || recovery_committed ||
        recovery_accounts_loaded) {
      return false;
    }
    if (!core->risk_gateway.LoadInitialState(accounts)) {
      return false;
    }

    recovered_accounts.assign(accounts.begin(), accounts.end());
    {
      std::lock_guard account_lock(account_ids_mutex);
      for (const riskgate::AccountInitialState& account : accounts) {
        account_ids.insert(account.account_id);
      }
    }
    recovery_accounts_loaded = true;
    return true;
  }

  bool RecoverMatchState(trading::SymbolId symbol_id,
                         matchcore::SnapshotBackend& backend) {
    std::lock_guard lock(lifecycle_mutex);
    if (started || stopped || recovery_committed || symbol_id == 0) {
      return false;
    }
    if (std::any_of(
            recovered_matches.begin(), recovered_matches.end(),
            [symbol_id](const RecoveredMatch& recovered) {
              return recovered.symbol_id == symbol_id;
            })) {
      return false;
    }

    matchcore::RecoveryResult<kOrderCapacityPerShard> result;
    if (!matchcore::RecoveryLoader<kOrderCapacityPerShard>(backend)
             .Load(symbol_id, &result)) {
      return false;
    }
    recovered_matches.push_back({
        .symbol_id = symbol_id,
        .result = std::move(result),
    });
    return true;
  }

  bool CommitRecovery() {
    std::lock_guard lock(lifecycle_mutex);
    if (started || stopped || recovery_committed) {
      return false;
    }

    trading::SeqNum next_order_seq_num = initial_order_seq_num;
    trading::SeqNum snapshot_feed_seq_num = initial_feed_seq_num;
    // 各标的快照位点可能不同，取全局最大值续接下一段序号。
    for (const RecoveredMatch& recovered : recovered_matches) {
      const matchcore::SnapshotMetadata& metadata =
          recovered.result.metadata;
      if (metadata.last_seq_num ==
              std::numeric_limits<trading::SeqNum>::max() ||
          metadata.last_feed_seq_num ==
              std::numeric_limits<trading::SeqNum>::max()) {
        return false;
      }
      next_order_seq_num =
          std::max(next_order_seq_num, metadata.last_seq_num + 1);
      snapshot_feed_seq_num =
          std::max(snapshot_feed_seq_num,
                   metadata.last_feed_seq_num + 1);
    }

    std::vector<trading::MarketFeedFrame> recovery_frames;
    trading::SeqNum next_feed_seq_num = snapshot_feed_seq_num;
    // 恢复帧先统一编号，Egress 从最后一个快照帧之后启动。
    for (RecoveredMatch& recovered : recovered_matches) {
      MatchShard::Book& book = *recovered.result.book;
      const matchcore::SnapshotMetadata& metadata =
          recovered.result.metadata;
      if (next_feed_seq_num ==
          std::numeric_limits<trading::SeqNum>::max()) {
        return false;
      }
      recovery_frames.push_back({
          .feed_seq_num = next_feed_seq_num++,
          .timestamp_ns = 0,
          .price = 0,
          .qty = 0,
          .snapshot_id = metadata.latest_snap_id,
          .symbol_id = recovered.symbol_id,
          .frame_type =
              trading::MarketFeedFrameType::kSnapshotBegin,
          .side = trading::Side::kBuy,
          .flags = trading::kMarketFeedFlagSnapshot,
          .reserved = 0,
      });
      const auto append_levels =
          [&](trading::Side side,
              const std::vector<trading::L2LevelDelta>& levels) {
            for (const trading::L2LevelDelta& level : levels) {
              recovery_frames.push_back({
                  .feed_seq_num = next_feed_seq_num,
                  .timestamp_ns = 0,
                  .price = level.price,
                  .qty = level.new_total_qty,
                  .snapshot_id = metadata.latest_snap_id,
                  .symbol_id = recovered.symbol_id,
                  .frame_type =
                      trading::MarketFeedFrameType::kL2LevelUpdate,
                  .side = side,
                  .flags = trading::kMarketFeedFlagSnapshot,
                  .reserved = 0,
              });
              if (next_feed_seq_num ==
                  std::numeric_limits<trading::SeqNum>::max()) {
                return false;
              }
              ++next_feed_seq_num;
            }
            return true;
          };
      if (!append_levels(
              trading::Side::kBuy,
              book.ExportL2Snapshot(trading::Side::kBuy,
                                    feedhub::kMaxL2Depth)) ||
          !append_levels(
              trading::Side::kSell,
              book.ExportL2Snapshot(trading::Side::kSell,
                                    feedhub::kMaxL2Depth))) {
        return false;
      }
      if (next_feed_seq_num ==
          std::numeric_limits<trading::SeqNum>::max()) {
        return false;
      }
      recovery_frames.push_back({
          .feed_seq_num = next_feed_seq_num++,
          .timestamp_ns = 0,
          .price = 0,
          .qty = 0,
          .snapshot_id = metadata.latest_snap_id,
          .symbol_id = recovered.symbol_id,
          .frame_type = trading::MarketFeedFrameType::kSnapshotEnd,
          .side = trading::Side::kSell,
          .flags = trading::kMarketFeedFlagSnapshot,
          .reserved = 0,
      });
    }

    // 所有恢复数据校验成功后再替换核心，失败时接单闸门保持关闭。
    std::unique_ptr<Core> rebuilt;
    try {
      rebuilt = std::make_unique<Core>(
          config_store, idempotency, pending_risk, fee_terms_,
          working_store_bridge, feed_bridge, oms_event_sink,
          trade_id_allocator_, next_order_seq_num,
          next_feed_seq_num, snapshot_writer.get(),
          match_snapshot_interval, session_fsm.phase(),
          call_auction_waiter
#if TRADEBRIDGE_ENABLE_TELEMETRY
          ,
          latency_tracker_ != nullptr ? &risk_timestamps_ : nullptr
#endif
      );
#if TRADEBRIDGE_ENABLE_TELEMETRY
      InstallCoreTelemetryHooks(*rebuilt);
#endif
    } catch (...) {
      return false;
    }
    if (recovery_accounts_loaded &&
        !rebuilt->risk_gateway.LoadInitialState(recovered_accounts)) {
      return false;
    }
    for (RecoveredMatch& recovered : recovered_matches) {
      const std::size_t shard_index =
          recovered.symbol_id % kMatchShardCount;
      rebuilt->shards[shard_index]->RestoreBook(
          recovered.symbol_id, std::move(recovered.result.book),
          recovered.result.metadata.latest_snap_id,
          recovered.result.last_seq_num);
    }

    auto rebuilt_gap_detector =
        std::make_unique<feedhub::GapDetector>(snapshot_feed_seq_num);
    std::unordered_map<trading::SymbolId,
                       std::unique_ptr<feedhub::L2OrderBook>>
        rebuilt_l2_books;
    for (const trading::MarketFeedFrame& frame : recovery_frames) {
      if (rebuilt_gap_detector->OnSequence(frame.feed_seq_num) ==
          feedhub::GapStatus::kGapDetected) {
        return false;
      }
      if (frame.frame_type !=
          trading::MarketFeedFrameType::kL2LevelUpdate) {
        continue;
      }
      std::unique_ptr<feedhub::L2OrderBook>& feed_book =
          rebuilt_l2_books[frame.symbol_id];
      if (feed_book == nullptr) {
        feed_book =
            std::make_unique<feedhub::L2OrderBook>(frame.symbol_id);
      }
      if (!feed_book->ApplyDelta(
              {
                  .symbol_id = frame.symbol_id,
                  .side = frame.side,
                  .price = frame.price,
                  .new_total_qty = frame.qty,
                  .new_order_count = 1,
              },
              frame.feed_seq_num, frame.timestamp_ns)) {
        return false;
      }
    }

    core = std::move(rebuilt);
    gap_detector = std::move(rebuilt_gap_detector);
    {
      std::lock_guard feed_lock(feed_mutex);
      l2_books = std::move(rebuilt_l2_books);
    }
    if (!recovery_frames.empty()) {
      feed_frames.fetch_add(recovery_frames.size(),
                            std::memory_order_relaxed);
      last_feed_seq_num.store(recovery_frames.back().feed_seq_num,
                              std::memory_order_relaxed);
    }
    cursor.next_order_seq_num = next_order_seq_num;
    cursor.next_feed_seq_num = next_feed_seq_num;
    recovery_committed = true;
    recovered_matches.clear();
    return true;
  }

  TradingRuntimeRecoveryCursor RecoveryCursor() const {
    std::lock_guard lock(lifecycle_mutex);
    return cursor;
  }

  bool TransitionSession(trading::SessionPhase next_phase,
                         std::uint64_t timestamp_ns) {
    std::lock_guard lock(lifecycle_mutex);
    if (!accepting.load(std::memory_order_acquire) || stopped ||
        !session_fsm.TransitionTo(
            next_phase, ++session_transition_seq_, timestamp_ns)) {
      return false;
    }
    while (!core->sequencer.SubmitSessionTransition(
        next_phase, timestamp_ns)) {
      std::this_thread::yield();
    }
    return true;
  }

  std::optional<matchcore::CallAuctionResult> ExecuteCallAuction(
      trading::SymbolId symbol_id, trading::Price reference_price,
      std::uint64_t timestamp_ns) {
    std::lock_guard lock(lifecycle_mutex);
    if (!accepting.load(std::memory_order_acquire) || stopped ||
        symbol_id == 0 || reference_price <= 0 ||
        (session_fsm.phase() !=
             trading::SessionPhase::kOpeningAuction &&
         session_fsm.phase() !=
             trading::SessionPhase::kClosingAuction)) {
      return std::nullopt;
    }

    const std::uint64_t control_id =
        call_auction_waiter.Allocate();
    while (!core->sequencer.SubmitCallAuction(
        control_id, symbol_id, reference_price, timestamp_ns)) {
      std::this_thread::yield();
    }
    return call_auction_waiter.Wait(control_id);
  }

  trading::SessionPhase session_phase() const noexcept {
    std::lock_guard lock(lifecycle_mutex);
    return session_fsm.phase();
  }

  TradingRuntimeStats Stats() const {
    const oms::AsyncPersistenceWorkerStats persistence_stats =
        persistence_worker == nullptr
            ? oms::AsyncPersistenceWorkerStats{}
            : persistence_worker->Stats();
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
        .working_journal_appends =
            working_store_bridge.working_journal_appends(),
        .working_journal_append_failures =
            working_store_bridge.working_journal_append_failures(),
        .async_persistence_batches =
            persistence_stats.consumed_batches,
        .async_persisted_orders =
            persistence_stats.persisted_orders,
        .async_persistence_failures =
            persistence_stats.failed_batch_attempts,
        .async_last_persisted_sequence =
            persistence_stats.last_persisted_sequence,
        .async_persistence_failed = persistence_stats.failed,
        .match_journals =
            snapshot_writer == nullptr
                ? 0
                : snapshot_writer->journal_count(),
        .match_snapshots =
            snapshot_writer == nullptr
                ? 0
                : snapshot_writer->snapshot_count(),
        .match_persistence_failed =
            snapshot_writer != nullptr &&
            snapshot_writer->failed(),
        .last_feed_seq_num =
            last_feed_seq_num.load(std::memory_order_relaxed),
    };
  }

  void ExportLatencyReport(std::ostream& os) const {
#if TRADEBRIDGE_ENABLE_TELEMETRY
    if (latency_tracker_ == nullptr) {
      return;
    }
    std::lock_guard lock(latency_histograms_mutex_);
    latency_histograms_.DumpReport(os);
#else
    static_cast<void>(os);
#endif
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
          core->risk_gateway.FindAccount(account_id);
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
      for (const std::unique_ptr<MatchShard>& shard : core->shards) {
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
          .last_feed_seq_num = core->egress->last_feed_seq_num(),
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
  std::mutex report_mutex;
  oms::ReportDispatcher report_dispatcher;
  std::unique_ptr<event_bus::ShmJournal> fast_journal;
  std::unique_ptr<event_bus::ShmPublisher<
      oms::WorkingOrderCommit>>
      working_order_journal;
  std::unique_ptr<oms::AsyncPersistenceWorker> persistence_worker;
  RuntimeWorkingStore working_store_bridge;
  oms::IdempotencyGuard idempotency;
  oms::PendingRiskTable pending_risk;

#if TRADEBRIDGE_ENABLE_TELEMETRY
  TelemetryRuntimeOptions telemetry_options;
  std::unique_ptr<telemetry::LatencyTracker> latency_tracker_;
  telemetry::MetricsRegistry* metrics_{nullptr};
  mutable std::mutex latency_histograms_mutex_;
  telemetry::LatencyHistogramSet latency_histograms_;
  RiskTimestampTable risk_timestamps_;
#endif

  FeedBus feed_bus;
  FeedBridge feed_bridge;
  mutable std::mutex trade_volume_mutex;
  std::map<trading::SymbolId, trading::Qty> feedhub_trade_qty;
  std::map<trading::SymbolId, trading::Qty> matchcore_trade_qty;
  RuntimeOmsEventSink oms_event_sink;
  std::unique_ptr<FeedBus::ConsumerCursor> feed_cursor;

  matchcore::TradeIdRangeAllocator& trade_id_allocator_;
  oms::OrderFeeTermsProvider& fee_terms_;
  std::vector<riskgate::AccountInitialState> recovered_accounts;
  std::vector<RecoveredMatch> recovered_matches;
  bool recovery_accounts_loaded{false};
  bool recovery_committed{false};
  const std::size_t match_snapshot_interval;
  std::unique_ptr<matchcore::AsyncSnapshotWriter> snapshot_writer;
  CallAuctionWaiter call_auction_waiter;
  matchcore::TradingSessionFSM session_fsm;
  std::unique_ptr<Core> core;
  std::unique_ptr<feedhub::GapDetector> gap_detector;
  const trading::SeqNum initial_order_seq_num;
  const trading::SeqNum initial_feed_seq_num;
  TradingRuntimeRecoveryCursor cursor;

  mutable std::mutex feed_mutex;
  std::unordered_map<trading::SymbolId,
                     std::unique_ptr<feedhub::L2OrderBook>>
      l2_books;
  std::unordered_map<trading::SymbolId,
                     std::unique_ptr<feedhub::BarAggregator>>
      bar_aggregators;

  mutable std::mutex lifecycle_mutex;
  std::mutex submission_mutex;
  std::mutex task_mutex;
  mutable std::mutex account_ids_mutex;
  std::unordered_set<trading::AccountId> account_ids;
  std::condition_variable submissions_empty;
  std::atomic<bool> accepting{false};
#if TRADEBRIDGE_ENABLE_TELEMETRY
  std::atomic<std::size_t> pending_submissions{0};
#endif
  std::size_t outstanding_submissions{0};
  std::vector<std::unique_ptr<raftproxy::Task<void>>> submission_tasks;
  bool started{false};
  bool stopped{false};
  trading::SeqNum session_transition_seq_{0};

  std::jthread feed_thread;
  std::jthread report_thread;
  std::array<std::jthread, kMatchShardCount> shard_threads;
  std::jthread egress_thread;
  std::jthread sequencer_thread;
  std::jthread decision_thread;
  std::jthread snapshot_thread;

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
  if (!impl_->core->risk_gateway.RegisterAccount(
          account_id, available_cash)) {
    return false;
  }
  std::lock_guard lock(impl_->account_ids_mutex);
  impl_->account_ids.insert(account_id);
  return true;
}

bool TradingRuntime::SetAvailablePosition(
    trading::AccountId account_id, trading::SymbolId symbol_id,
    trading::Qty available_qty) {
  return impl_->core->risk_gateway.SetAvailablePosition(
      account_id, symbol_id, available_qty);
}

bool TradingRuntime::LoadRecoveredAccounts(
    std::span<const riskgate::AccountInitialState> accounts) {
  return impl_->LoadRecoveredAccounts(accounts);
}

bool TradingRuntime::RecoverMatchState(
    trading::SymbolId symbol_id,
    matchcore::SnapshotBackend& backend) {
  return impl_->RecoverMatchState(symbol_id, backend);
}

bool TradingRuntime::CommitRecovery() {
  return impl_->CommitRecovery();
}

TradingRuntimeRecoveryCursor TradingRuntime::RecoveryCursor() const {
  return impl_->RecoveryCursor();
}

bool TradingRuntime::Start() { return impl_->Start(); }

bool TradingRuntime::UpdateRiskConfig(
    const riskgate::RiskConfig& config) {
  return impl_->config_store.Update(config);
}

bool TradingRuntime::TransitionSession(
    trading::SessionPhase next_phase,
    std::uint64_t timestamp_ns) {
  return impl_->TransitionSession(next_phase, timestamp_ns);
}

std::optional<matchcore::CallAuctionResult>
TradingRuntime::ExecuteCallAuction(
    trading::SymbolId symbol_id, trading::Price reference_price,
    std::uint64_t timestamp_ns) {
  return impl_->ExecuteCallAuction(
      symbol_id, reference_price, timestamp_ns);
}

trading::SessionPhase TradingRuntime::session_phase() const noexcept {
  return impl_->session_phase();
}

void TradingRuntime::Shutdown() { impl_->Shutdown(); }

bool TradingRuntime::WaitForPersistence(
    std::chrono::milliseconds timeout) {
  return impl_->WaitForPersistence(timeout);
}

bool TradingRuntime::IsRunning() const noexcept {
  return impl_->accepting.load(std::memory_order_acquire);
}

std::future<oms::OrderPipelineResult> TradingRuntime::Submit(
    oms::OrderSubmitRequest request) {
  if (!impl_->BeginSubmission()) {
    oms::OrderPipelineResult rejected;
    rejected.status = oms::OrderPipelineStatus::kPublishError;
    rejected.order_id = request.command.order_id;
    rejected.meta = request.command.meta;
    std::promise<oms::OrderPipelineResult> promise;
    std::future<oms::OrderPipelineResult> future = promise.get_future();
    promise.set_value(rejected);
    return future;
  }

#if TRADEBRIDGE_ENABLE_TELEMETRY
  if (impl_->latency_tracker_ != nullptr) {
    impl_->latency_tracker_->RecordStage(
        request.command.meta, telemetry::Stage::kIngress);
  }
  if (impl_->metrics_ != nullptr) {
    impl_->metrics_->RecordEvent(telemetry::MetricsModule::kOms);
    impl_->metrics_->SetQueueDepth(
        telemetry::MetricsModule::kOms, impl_->OmsQueueDepth());
  }
#endif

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

void TradingRuntime::ExportLatencyReport(std::ostream& os) const {
  impl_->ExportLatencyReport(os);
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
