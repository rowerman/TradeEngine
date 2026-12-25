#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/base/thread.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace te::net {

class ThreadPool : public NonCopyable {
 public:
  using Task = std::function<void()>;

  explicit ThreadPool(std::string name_arg = std::string("ThreadPool"));
  ~ThreadPool();

  // Non-positive limits make the task queue unbounded.
  void SetMaxQueueSize(int max_size);
  void SetThreadInitCallback(Task cb);
  const std::string& Name() const noexcept { return name_; }
  std::size_t QueueSize() const;

  void Start(int num_threads);
  // Stops accepting tasks, drains accepted tasks, and joins all workers.
  // Calling Stop() from inside a worker task deadlocks while joining itself.
  void Stop();
  void Run(Task task);

 private:
  enum class State { kIdle, kRunning, kStopped };

  void RunInThread(Task init_callback);
  Task Take();
  bool IsFull() const noexcept;

  std::string name_;
  std::mutex lifecycle_mutex_;
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::condition_variable not_full_;
  std::deque<Task> queue_;
  Task thread_init_callback_;
  std::size_t max_queue_size_;
  State state_;
  std::size_t expected_threads_{0};
  std::vector<std::unique_ptr<Thread>> threads_;
};

}  // namespace te::net
