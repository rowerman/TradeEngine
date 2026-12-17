#include "omsledger/storage/async_persistence_worker.h"

#include <stdexcept>
#include <utility>
#include <vector>

namespace oms {

AsyncPersistenceWorker::AsyncPersistenceWorker(
    const event_bus::ShmJournal& journal,
    OrderWorkingStore& working_store,
    AsyncPersistenceWorkerOptions options)
    : journal_(journal),
      working_store_(working_store),
      options_(options),
      subscriber_(journal, options.initial_sequence),
      last_persisted_sequence_(options.initial_sequence) {
  if (options_.batch_size == 0 ||
      options_.max_batch_attempts == 0 ||
      options_.poll_interval <= std::chrono::microseconds::zero()) {
    throw std::invalid_argument("异步落盘配置非法");
  }
}

AsyncPersistenceWorker::~AsyncPersistenceWorker() { Stop(); }

bool AsyncPersistenceWorker::Start() {
  std::lock_guard lock(state_mutex_);
  if (started_ || failed_ || !subscriber_.valid()) {
    return false;
  }
  started_ = true;
  thread_ = std::jthread([this] { Run(); });
  return true;
}

void AsyncPersistenceWorker::Stop() {
  {
    std::lock_guard lock(state_mutex_);
    stop_requested_ = true;
  }
  state_changed_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

bool AsyncPersistenceWorker::WaitForDrain(
    std::chrono::milliseconds timeout) {
  const std::uint64_t target = journal_.write_seq();
  std::unique_lock lock(state_mutex_);
  const bool ready = state_changed_.wait_for(lock, timeout, [this, target] {
    return failed_ || last_persisted_sequence_ >= target;
  });
  return ready && !failed_ && last_persisted_sequence_ >= target;
}

AsyncPersistenceWorkerStats AsyncPersistenceWorker::Stats() const {
  std::lock_guard lock(state_mutex_);
  return {
      .consumed_batches = consumed_batches_,
      .persisted_orders = persisted_orders_,
      .failed_batch_attempts = failed_batch_attempts_,
      .last_persisted_sequence = last_persisted_sequence_,
      .failed = failed_,
      .error = error_,
  };
}

OrderCommitStatus AsyncPersistenceWorker::CommitBatch(
    const std::vector<WorkingOrderCommit>& batch) {
  try {
    raftproxy::Task<OrderCommitStatus> task =
        working_store_.CommitWorkingBatch(batch);
    task.Resume();
    while (!task.Done()) {
      std::this_thread::yield();
    }
    return std::move(task).Result();
  } catch (...) {
    return OrderCommitStatus::kError;
  }
}

void AsyncPersistenceWorker::RecordFailure(std::string error) {
  {
    std::lock_guard lock(state_mutex_);
    failed_ = true;
    error_ = std::move(error);
  }
  state_changed_.notify_all();
}

void AsyncPersistenceWorker::Run() {
  std::vector<WorkingOrderCommit> batch;
  batch.reserve(options_.batch_size);

  while (true) {
    batch.clear();
    while (batch.size() < options_.batch_size) {
      WorkingOrderCommit commit;
      const event_bus::ReadStatus status = subscriber_.TryRead(commit);
      if (status == event_bus::ReadStatus::kOk) {
        batch.push_back(commit);
        continue;
      }
      if (status == event_bus::ReadStatus::kOverrun) {
        RecordFailure("Working 日志已被覆盖，无法保证落盘完整性");
        return;
      }
      break;
    }

    if (!batch.empty()) {
      bool committed = false;
      for (std::uint32_t attempt = 1;
           attempt <= options_.max_batch_attempts; ++attempt) {
        const OrderCommitStatus status = CommitBatch(batch);
        if (status == OrderCommitStatus::kCommitted) {
          const std::uint64_t sequence = subscriber_.read_seq();
          {
            std::lock_guard lock(state_mutex_);
            ++consumed_batches_;
            persisted_orders_ += batch.size();
            last_persisted_sequence_ = sequence;
            error_.clear();
          }
          state_changed_.notify_all();
          committed = true;
          break;
        }

        {
          std::lock_guard lock(state_mutex_);
          ++failed_batch_attempts_;
        }
        if (attempt == options_.max_batch_attempts) {
          RecordFailure("Working 日志批量落盘重试耗尽");
          return;
        }
        if (options_.retry_delay.count() > 0) {
          std::this_thread::sleep_for(options_.retry_delay);
        }
      }
      if (!committed) {
        return;
      }
      continue;
    }

    {
      std::unique_lock lock(state_mutex_);
      if (stop_requested_) {
        return;
      }
      state_changed_.wait_for(lock, options_.poll_interval);
    }
  }
}

}  // namespace oms
