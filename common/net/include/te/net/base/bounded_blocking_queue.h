#pragma once

#include "te/net/base/noncopyable.h"

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace te::net {

template <typename T>
class BoundedBlockingQueue : public NonCopyable {
 public:
  explicit BoundedBlockingQueue(std::size_t capacity)
      : buffer_(capacity),
        capacity_(capacity),
        head_(0),
        tail_(0),
        size_(0) {
    if (capacity_ == 0) {
      throw std::invalid_argument("capacity must be greater than zero");
    }
  }

  void Put(const T& x) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      not_full_.wait(lock, [this] { return size_ < capacity_; });
      buffer_[tail_].emplace(x);
      tail_ = (tail_ + 1) % capacity_;
      ++size_;
    }
    not_empty_.notify_one();
  }

  void Put(T&& x) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      not_full_.wait(lock, [this] { return size_ < capacity_; });
      buffer_[tail_].emplace(std::move(x));
      tail_ = (tail_ + 1) % capacity_;
      ++size_;
    }
    not_empty_.notify_one();
  }

  T Take() {
    std::unique_lock<std::mutex> lock(mutex_);
    not_empty_.wait(lock, [this] { return size_ > 0; });
    T value(std::move(*buffer_[head_]));
    buffer_[head_].reset();
    head_ = (head_ + 1) % capacity_;
    --size_;
    lock.unlock();
    not_full_.notify_one();
    return value;
  }

  bool Empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return size_ == 0;
  }

  bool Full() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return size_ == capacity_;
  }

  std::size_t Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return size_;
  }

  std::size_t Capacity() const noexcept { return capacity_; }

 private:
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::condition_variable not_full_;
  std::vector<std::optional<T>> buffer_;
  std::size_t capacity_;
  std::size_t head_;
  std::size_t tail_;
  std::size_t size_;
};

}  // namespace te::net
