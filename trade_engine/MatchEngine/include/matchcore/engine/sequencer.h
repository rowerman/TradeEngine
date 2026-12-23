#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <stdexcept>
#include <stop_token>
#include <type_traits>
#include <vector>

#include "matchcore/common/mpsc_queue.h"
#include "matchcore/common/spsc_queue.h"
#include "trading_common/events.h"
#include "trading_common/spin_wait.h"

namespace matchcore {

enum class SequencerCommandKind : std::uint8_t {
  kOrder = 0,
  kSessionTransition = 1,
  kCallAuction = 2,
};

// Sequencer 入口同时承载订单和内部生命周期控制命令。
struct alignas(8) SequencerInput {
  SequencerCommandKind kind{SequencerCommandKind::kOrder};
  std::array<std::uint8_t, 7> reserved{};
  trading::OrderCommand command{};
};

static_assert(std::is_trivially_copyable_v<SequencerInput>);
static_assert(sizeof(SequencerInput) == 192);
static_assert(alignof(SequencerInput) == 64);

// 带全局定序号的命令，作为 Sequencer 到 MatchingShard 的传输单元。
struct alignas(8) SequencedCommand {
  trading::SeqNum seq_num{0};
  SequencerCommandKind kind{SequencerCommandKind::kOrder};
  std::array<std::uint8_t, 7> reserved{};
  trading::OrderCommand command{};
};

static_assert(std::is_trivially_copyable_v<SequencedCommand>);
static_assert(sizeof(SequencedCommand) == 192);
static_assert(alignof(SequencedCommand) == 64);

// 可选可空观测回调，保持 MatchEngine 与 telemetry 零依赖解耦。
struct MatchTelemetryHooks {
  void* context{nullptr};
  void (*on_event)(void* context,
                   trading::TraceAndOrderMeta& meta){nullptr};
  void (*on_backpressure)(void* context){nullptr};
  void (*on_queue_depth)(void* context, std::size_t depth){nullptr};
};

// 订单入口适配器保持 Push(OrderCommand) 契约，同时允许运行时提交控制命令。
template <std::size_t Capacity>
class SequencerInputQueue {
 public:
  [[nodiscard]] bool Push(
      const trading::OrderCommand& command) noexcept {
    return queue_.Push({
        .kind = SequencerCommandKind::kOrder,
        .reserved = {},
        .command = command,
    });
  }

  [[nodiscard]] bool Push(const SequencerInput& input) noexcept {
    return queue_.Push(input);
  }

  std::size_t PopBatch(std::vector<SequencerInput>& output,
                       std::size_t max_items) {
    return queue_.PopBatch(output, max_items);
  }

  [[nodiscard]] std::size_t ApproxSize() const noexcept {
    return queue_.ApproxSize();
  }

 private:
  MpscQueue<SequencerInput, Capacity> queue_;
};

// N 个 shard 共用的单生产者单消费者命令通道。
template <std::size_t Capacity>
using SequencerChannel = SpscRingBuffer<SequencedCommand, Capacity>;

// 单线程定序器：汇聚 MPSC 输入，分配连续序号并按 symbol_id % N 路由。
template <std::size_t ShardCount, std::size_t InputCapacity = 4096,
          std::size_t ShardQueueCapacity = 4096,
          std::size_t BatchSize = 256>
  requires(ShardCount > 0) && (BatchSize > 0)
class Sequencer {
 public:
  using InputQueue = SequencerInputQueue<InputCapacity>;
  using OutputQueue = SequencerChannel<ShardQueueCapacity>;
  using size_type = std::size_t;

  explicit Sequencer(
      trading::SeqNum first_seq_num = 1,
      trading::SpinWaitPolicy wait_policy =
          trading::SpinWaitPolicy::kTiered)
      : next_seq_num_(first_seq_num), wait_(wait_policy) {
    if (first_seq_num == 0) {
      throw std::invalid_argument("首个定序号不能为 0");
    }
    input_batch_.reserve(BatchSize);
  }

  Sequencer(const Sequencer&) = delete;
  Sequencer& operator=(const Sequencer&) = delete;
  Sequencer(Sequencer&&) = delete;
  Sequencer& operator=(Sequencer&&) = delete;

  [[nodiscard]] static constexpr size_type shard_count() noexcept {
    return ShardCount;
  }

  void SetTelemetryHooks(MatchTelemetryHooks hooks) noexcept {
    telemetry_hooks_ = hooks;
  }

  // 多个上游线程调用；入口满时返回 false，由调用方重试。
  [[nodiscard]] bool Submit(const trading::OrderCommand& command) noexcept {
    return input_.Push(command);
  }

  // 广播交易时段切换；返回 false 表示入口队列已满。
  [[nodiscard]] bool SubmitSessionTransition(
      trading::SessionPhase next_phase,
      std::uint64_t timestamp_ns) noexcept {
    trading::OrderCommand control;
    control.timestamp_ns = timestamp_ns;
    control.meta.session_phase =
        static_cast<std::uint8_t>(next_phase);
    return input_.Push({
        .kind = SequencerCommandKind::kSessionTransition,
        .reserved = {},
        .command = control,
    });
  }

  // 向目标标的分片提交一次集合竞价控制；返回 false 表示入口队列已满。
  [[nodiscard]] bool SubmitCallAuction(
      std::uint64_t control_id, trading::SymbolId symbol_id,
      trading::Price reference_price,
      std::uint64_t timestamp_ns) noexcept {
    trading::OrderCommand control;
    control.req_id = control_id;
    control.symbol_id = symbol_id;
    control.price = reference_price;
    control.timestamp_ns = timestamp_ns;
    return input_.Push({
        .kind = SequencerCommandKind::kCallAuction,
        .reserved = {},
        .command = control,
    });
  }

  // 单线程批量定序和路由；目标 shard 队列满时等待消费者释放空间。
  size_type DispatchBatch(size_type max_commands = BatchSize) {
    const size_type batch_limit =
        std::min(max_commands, input_batch_.capacity());
    const size_type received = input_.PopBatch(input_batch_, batch_limit);
    if (received > 0 && telemetry_hooks_.on_queue_depth != nullptr) {
      telemetry_hooks_.on_queue_depth(telemetry_hooks_.context,
                                      input_.ApproxSize());
    }

    for (const SequencerInput& input : input_batch_) {
      const trading::SeqNum seq_num = next_seq_num_++;
      const SequencedCommand sequenced{
          .seq_num = seq_num,
          .kind = input.kind,
          .reserved = {},
          .command = input.command,
      };
      if (input.kind == SequencerCommandKind::kSessionTransition) {
        for (OutputQueue& target : shard_queues_) {
          while (!target.TryPush(sequenced)) {
            if (telemetry_hooks_.on_backpressure != nullptr) {
              telemetry_hooks_.on_backpressure(telemetry_hooks_.context);
            }
            wait_.Wait();
          }
        }
      } else {
        OutputQueue& target =
            shard_queues_[input.command.symbol_id % ShardCount];
        while (!target.TryPush(sequenced)) {
          if (telemetry_hooks_.on_backpressure != nullptr) {
            telemetry_hooks_.on_backpressure(telemetry_hooks_.context);
          }
          wait_.Wait();
        }
      }
      wait_.Reset();
      last_dispatched_seq_num_.store(seq_num, std::memory_order_relaxed);
    }
    return received;
  }

  // 持续运行直到收到停止请求；调用前必须已有 shard 消费者。
  void Run(std::stop_token stop_token,
           size_type max_commands_per_batch = BatchSize) {
    while (!stop_token.stop_requested()) {
      if (DispatchBatch(max_commands_per_batch) == 0) {
        wait_.Wait();
      } else {
        wait_.Reset();
      }
    }
  }

  [[nodiscard]] InputQueue& input_queue() noexcept {
    return input_;
  }

  [[nodiscard]] const InputQueue& input_queue() const noexcept {
    return input_;
  }

  [[nodiscard]] OutputQueue& ShardQueue(size_type shard_id) noexcept {
    return shard_queues_[shard_id];
  }

  [[nodiscard]] const OutputQueue& ShardQueue(size_type shard_id) const noexcept {
    return shard_queues_[shard_id];
  }

  [[nodiscard]] trading::SeqNum last_dispatched_seq_num() const noexcept {
    return last_dispatched_seq_num_.load(std::memory_order_relaxed);
  }

 private:
  InputQueue input_;
  std::array<OutputQueue, ShardCount> shard_queues_{};
  trading::SeqNum next_seq_num_;
  std::atomic<trading::SeqNum> last_dispatched_seq_num_{0};
  std::vector<SequencerInput> input_batch_;
  trading::SpinWait wait_;
  MatchTelemetryHooks telemetry_hooks_{};
};

}  // namespace matchcore
