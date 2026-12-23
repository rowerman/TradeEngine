#include "te/net/base/countdown_latch.h"

#include <mutex>

namespace te::net {

CountDownLatch::CountDownLatch(int count) : count_(count) {}

void CountDownLatch::Wait() {
  std::unique_lock<std::mutex> lock(mutex_);
  while (count_ > 0) {
    condition_.wait(lock);
  }
}

void CountDownLatch::CountDown() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (count_ > 0) {
    --count_;
    if (count_ == 0) {
      condition_.notify_all();
    }
  }
}

int CountDownLatch::GetCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return count_;
}

}  // namespace te::net
