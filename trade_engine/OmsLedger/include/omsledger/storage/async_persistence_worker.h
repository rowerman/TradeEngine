#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "event_bus/shm_channel.h"
#include "event_bus/shm_journal.h"
#include "omsledger/coro/order_pipeline.h"

namespace oms {

struct AsyncPersistenceWorkerOptions {
  std::size_t batch_size{256};
  std::uint32_t max_batch_attempts{80};
  std::chrono::microseconds poll_interval{50};
  std::chrono::milliseconds retry_delay{10};
  std::uint64_t initial_sequence{0};
};

struct AsyncPersistenceWorkerStats {
  std::uint64_t consumed_batches{0};
  std::uint64_t persisted_orders{0};
  std::uint64_t failed_batch_attempts{0};
  std::uint64_t last_persisted_sequence{0};
  bool failed{false};
  std::string error;
};

// 从 SHM Working 日志批量消费记录并异步提交下游存储。
class AsyncPersistenceWorker final {
 public:
  AsyncPersistenceWorker(
      const event_bus::ShmJournal& journal,
      OrderWorkingStore& working_store,
      AsyncPersistenceWorkerOptions options = {});
  ~AsyncPersistenceWorker();

  AsyncPersistenceWorker(const AsyncPersistenceWorker&) = delete;
  AsyncPersistenceWorker& operator=(const AsyncPersistenceWorker&) =
      delete;
  AsyncPersistenceWorker(AsyncPersistenceWorker&&) = delete;
  AsyncPersistenceWorker& operator=(AsyncPersistenceWorker&&) = delete;

  // 启动后台消费者；同一个实例只允许启动一次。
  [[nodiscard]] bool Start();

  // 排空当前已发布记录后停止后台线程。
  void Stop();

  // 等待调用时刻已发布的全部记录成功持久化。
  [[nodiscard]] bool WaitForDrain(
      std::chrono::milliseconds timeout);

  [[nodiscard]] AsyncPersistenceWorkerStats Stats() const;

 private:
  void Run();
  [[nodiscard]] OrderCommitStatus CommitBatch(
      const std::vector<WorkingOrderCommit>& batch);
  void RecordFailure(std::string error);

  const event_bus::ShmJournal& journal_;
  OrderWorkingStore& working_store_;
  AsyncPersistenceWorkerOptions options_;
  event_bus::ShmSubscriber<WorkingOrderCommit> subscriber_;

  mutable std::mutex state_mutex_;
  std::condition_variable state_changed_;
  std::jthread thread_;
  bool started_{false};
  bool stop_requested_{false};
  bool failed_{false};
  std::string error_;
  std::uint64_t consumed_batches_{0};
  std::uint64_t persisted_orders_{0};
  std::uint64_t failed_batch_attempts_{0};
  std::uint64_t last_persisted_sequence_{0};
};

}  // namespace oms
