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

// 带全局定序号的订单命令，作为 Sequencer 到 MatchingShard 的传输单元。
struct alignas(8) SequencedCommand {
  trading::SeqNum seq_num{0};
  trading::OrderCommand command{};
};

static_assert(std::is_trivially_copyable_v<SequencedCommand>);
static_assert(sizeof(SequencedCommand) == 192);
static_assert(alignof(SequencedCommand) == 64);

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
  using InputQueue = MpscQueue<trading::OrderCommand, InputCapacity>;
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

  // 多个上游线程调用；入口满时返回 false，由调用方重试。
  [[nodiscard]] bool Submit(const trading::OrderCommand& command) noexcept {
    return input_.Push(command);
  }

  // 单线程批量定序和路由；目标 shard 队列满时等待消费者释放空间。
  size_type DispatchBatch(size_type max_commands = BatchSize) {
    const size_type batch_limit =
        std::min(max_commands, input_batch_.capacity());
    const size_type received = input_.PopBatch(input_batch_, batch_limit);

    for (const auto& command : input_batch_) {
      const trading::SeqNum seq_num = next_seq_num_++;
      const SequencedCommand sequenced{
          .seq_num = seq_num,
          .command = command,
      };
      OutputQueue& target = shard_queues_[command.symbol_id % ShardCount];
      while (!target.TryPush(sequenced)) {
        wait_.Wait();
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
  std::vector<trading::OrderCommand> input_batch_;
  trading::SpinWait wait_;
};

}  // namespace matchcore
