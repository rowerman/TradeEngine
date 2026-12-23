#pragma once

#include "te/net/base/noncopyable.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>

namespace te::net {

template <typename T>
class BlockingQueue : public NonCopyable {
 public:
  BlockingQueue() = default;

  void Put(const T& x) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_.push_back(x);
    }
    not_empty_.notify_one();
  }

  void Put(T&& x) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_.push_back(std::move(x));
    }
    not_empty_.notify_one();
  }

  T Take() {
    std::unique_lock<std::mutex> lock(mutex_);
    not_empty_.wait(lock, [this] { return !queue_.empty(); });
    T value(std::move(queue_.front()));
    queue_.pop_front();
    return value;
  }

  std::deque<T> Drain() {
    std::deque<T> drained;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      drained.swap(queue_);
    }
    return drained;
  }

  std::size_t Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::deque<T> queue_;
};

}  // namespace te::net
