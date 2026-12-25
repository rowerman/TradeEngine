#include "te/net/base/thread_pool.h"

#include <cstddef>
#include <stdexcept>
#include <utility>

namespace te::net {

ThreadPool::ThreadPool(std::string name_arg)
    : name_(std::move(name_arg)),
      max_queue_size_(0),
      state_(State::kIdle) {}

ThreadPool::~ThreadPool() {
  Stop();
}

void ThreadPool::SetMaxQueueSize(int max_size) {
  const std::size_t new_max_size =
      max_size > 0 ? static_cast<std::size_t>(max_size) : 0;
  bool increased = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (max_queue_size_ != new_max_size) {
      increased =
          new_max_size == 0 || new_max_size > max_queue_size_;
      max_queue_size_ = new_max_size;
    }
  }
  if (increased) {
    not_full_.notify_all();
  }
}

void ThreadPool::SetThreadInitCallback(Task cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  thread_init_callback_ = std::move(cb);
}

std::size_t ThreadPool::QueueSize() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return queue_.size();
}

void ThreadPool::Start(int num_threads) {
  if (num_threads < 0) {
    throw std::invalid_argument("num_threads must not be negative");
  }

  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  Task init_callback;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ != State::kIdle || !threads_.empty()) {
      throw std::logic_error("ThreadPool already started or stopped");
    }

    init_callback = thread_init_callback_;
    expected_threads_ = static_cast<std::size_t>(num_threads);
    state_ = State::kRunning;
  }

  if (num_threads == 0) {
    if (!init_callback) {
      return;
    }
    try {
      init_callback();
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex_);
      expected_threads_ = 0;
      state_ = State::kIdle;
      throw;
    }
    return;
  }

  std::vector<std::unique_ptr<Thread>> started_threads;
  try {
    started_threads.reserve(static_cast<std::size_t>(num_threads));
    for (int i = 0; i < num_threads; ++i) {
      auto thread = std::make_unique<Thread>(
          [this, init_callback]() mutable {
            RunInThread(std::move(init_callback));
          },
          name_ + std::to_string(i));
      Thread* thread_ptr = thread.get();
      started_threads.push_back(std::move(thread));
      thread_ptr->Start();
    }
  } catch (...) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      state_ = State::kStopped;
      not_empty_.notify_all();
      not_full_.notify_all();
    }
    for (auto& thread : started_threads) {
      thread->Join();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      expected_threads_ = 0;
      state_ = State::kIdle;
    }
    throw;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    threads_ = std::move(started_threads);
  }
}

void ThreadPool::Stop() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  std::vector<std::unique_ptr<Thread>> threads;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == State::kIdle ||
        (state_ == State::kStopped && threads_.empty())) {
      return;
    }
    state_ = State::kStopped;
    not_empty_.notify_all();
    not_full_.notify_all();
    threads.swap(threads_);
  }

  for (auto& thread : threads) {
    thread->Join();
  }
}

void ThreadPool::Run(Task task) {
  if (!task) {
    return;
  }

  std::unique_lock<std::mutex> lock(mutex_);
  if (state_ == State::kStopped) {
    return;
  }
  if (state_ == State::kIdle || expected_threads_ == 0) {
    lock.unlock();
    task();
    return;
  }

  while (IsFull() && state_ == State::kRunning) {
    not_full_.wait(lock);
  }
  if (state_ != State::kRunning) {
    return;
  }

  queue_.push_back(std::move(task));
  lock.unlock();
  not_empty_.notify_one();
}

void ThreadPool::RunInThread(Task init_callback) {
  if (init_callback) {
    try {
      init_callback();
    } catch (...) {
    }
  }

  for (;;) {
    Task task = Take();
    if (!task) {
      break;
    }
    try {
      task();
    } catch (...) {
    }
  }
}

ThreadPool::Task ThreadPool::Take() {
  std::unique_lock<std::mutex> lock(mutex_);
  not_empty_.wait(lock, [this] {
    return !queue_.empty() || state_ != State::kRunning;
  });
  if (queue_.empty()) {
    return Task();
  }

  Task task = std::move(queue_.front());
  queue_.pop_front();
  lock.unlock();
  not_full_.notify_one();
  return task;
}

bool ThreadPool::IsFull() const noexcept {
  return max_queue_size_ > 0 && queue_.size() >= max_queue_size_;
}

}  // namespace te::net
