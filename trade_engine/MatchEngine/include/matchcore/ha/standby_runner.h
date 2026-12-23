#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>

#include "matchcore/book/order_snapshot.h"
#include "matchcore/engine/matching_shard.h"
#include "matchcore/ha/leader_lease_client.h"

namespace matchcore::ha {

// 主节点资格与任期查询接口，默认对接 LeaderLeaseClient，也便于单测注入。
struct EpochAuthority {
  std::function<bool()> is_leader;
  std::function<std::uint64_t()> current_epoch;

  static EpochAuthority FromLeaseClient(const LeaderLeaseClient& client) {
    return EpochAuthority{
        .is_leader = [&client] { return client.IsLeader(); },
        .current_epoch = [&client] { return client.CurrentEpoch(); },
    };
  }
};

// 给 MatchEvent 盖上新的 Fencing Token（term_epoch）及定序序号。
void StampMatchEventEpoch(trading::MatchEvent& event,
                          std::uint64_t term_epoch,
                          trading::SeqNum seq_num) noexcept;

// 按字节精确比较两份订单快照列表是否比特级一致。
[[nodiscard]] bool CompareOrderSnapshotsBitwise(
    std::span<const OrderSnapshot> lhs,
    std::span<const OrderSnapshot> rhs) noexcept;

// 计算订单快照序列的 64 位 FNV-1a 摘要，用于快速双机盘口核对。
[[nodiscard]] std::uint64_t ComputeSnapshotDigest(
    std::span<const OrderSnapshot> snapshots) noexcept;

// 出盘闸门：Standby 时静默丢弃出盘输出；升主后从 last_applied_seq + 1 无缝接管并打上新 term_epoch。
class StandbyEgressGate final {
 public:
  explicit StandbyEgressGate(EpochAuthority authority);

  StandbyEgressGate(const StandbyEgressGate&) = delete;
  StandbyEgressGate& operator=(const StandbyEgressGate&) = delete;

  // 处理一条撮合输出；仅当持有主权且 seq_num >= takeover_start_seq 时才转发。
  bool ProcessOutput(
      ShardOutput output,
      const std::function<void(const ShardOutput&)>& emit);

  // 查询当前是否处于对外出盘状态。
  [[nodiscard]] bool ShouldEmit() const noexcept;

  // 返回最近处理过的定序总线序号。
  [[nodiscard]] trading::SeqNum last_applied_seq() const noexcept {
    return last_applied_seq_.load(std::memory_order_acquire);
  }

  // 返回最近一次升主接管的起始序号（last_applied_seq + 1）。
  [[nodiscard]] trading::SeqNum takeover_start_seq() const noexcept {
    return takeover_start_seq_.load(std::memory_order_acquire);
  }

  // 返回当前生效的 Fencing Token（term_epoch）。
  [[nodiscard]] std::uint64_t active_epoch() const noexcept {
    return active_epoch_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::size_t emitted_count() const noexcept {
    return emitted_count_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::size_t suppressed_count() const noexcept {
    return suppressed_count_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::size_t takeover_count() const noexcept {
    return takeover_count_.load(std::memory_order_acquire);
  }

 private:
  EpochAuthority authority_;
  bool was_leader_{false};
  std::atomic<trading::SeqNum> last_applied_seq_{0};
  std::atomic<trading::SeqNum> takeover_start_seq_{0};
  std::atomic<std::uint64_t> active_epoch_{0};
  std::atomic<std::size_t> emitted_count_{0};
  std::atomic<std::size_t> suppressed_count_{0};
  std::atomic<std::size_t> takeover_count_{0};
};

// Standby 热备运行器：驱动确定性 MatchingShard 并通过 StandbyEgressGate 控制出盘闸门。
template <std::size_t OrderCapacity, std::size_t InputCapacity = 4096,
          std::size_t OutputCapacity = 8192>
class StandbyRunner final {
 public:
  using Shard = MatchingShard<OrderCapacity, InputCapacity, OutputCapacity>;
  using EmitCallback = std::function<void(const ShardOutput&)>;

  StandbyRunner(Shard& shard,
                EpochAuthority authority,
                EmitCallback emit_callback,
                trading::SpinWaitPolicy wait_policy =
                    trading::SpinWaitPolicy::kTiered)
      : shard_(shard),
        gate_(std::move(authority)),
        emit_callback_(std::move(emit_callback)),
        wait_(wait_policy) {}

  StandbyRunner(const StandbyRunner&) = delete;
  StandbyRunner& operator=(const StandbyRunner&) = delete;

  // 处理最多 max_commands 条已定序指令，并将产生的输出过闸门处理。
  std::size_t ProcessAvailable(std::size_t max_commands = 256) {
    const std::size_t processed = shard_.ProcessAvailable(max_commands);
    static_cast<void>(DrainOutputs(OutputCapacity));
    return processed;
  }

  // 将分片输出队列中的记录全部过闸门（静默丢弃或盖章转发）。
  std::size_t DrainOutputs(std::size_t max_outputs = 256) {
    std::size_t drained = 0;
    ShardOutput output;
    while (drained < max_outputs && shard_.TryPopOutput(output)) {
      gate_.ProcessOutput(std::move(output), emit_callback_);
      ++drained;
    }
    return drained;
  }

  // 持续消费定序总线直到收到停止请求。
  void Run(std::stop_token stop_token,
           std::size_t max_commands_per_batch = 256) {
    while (!stop_token.stop_requested()) {
      const std::size_t processed = ProcessAvailable(max_commands_per_batch);
      if (processed == 0) {
        wait_.Wait();
      } else {
        wait_.Reset();
      }
    }
    static_cast<void>(DrainOutputs(OutputCapacity));
  }

  // 导出指定标的当前完整订单簿快照，便于双机比特级一致性对比或快照卸载。
  [[nodiscard]] std::vector<OrderSnapshot> CaptureBookSnapshot(
      trading::SymbolId symbol_id,
      std::size_t chunk_size = 1024) const {
    const auto* book = shard_.FindBook(symbol_id);
    if (book == nullptr) {
      return {};
    }
    // 仅供单线程或停止后的快照导出。
    auto* mutable_book = const_cast<typename Shard::Book*>(book);
    std::vector<OrderSnapshot> snapshots;
    mutable_book->BeginOrderSnapshot();
    while (!mutable_book->AdvanceOrderSnapshot(chunk_size, snapshots)) {
    }
    return snapshots;
  }

  [[nodiscard]] const StandbyEgressGate& gate() const noexcept {
    return gate_;
  }

  [[nodiscard]] bool IsLeader() const noexcept {
    return gate_.ShouldEmit();
  }

  [[nodiscard]] trading::SeqNum last_applied_seq() const noexcept {
    return gate_.last_applied_seq();
  }

  [[nodiscard]] std::uint64_t active_epoch() const noexcept {
    return gate_.active_epoch();
  }

 private:
  Shard& shard_;
  StandbyEgressGate gate_;
  EmitCallback emit_callback_;
  trading::SpinWait wait_;
};

}  // namespace matchcore::ha
