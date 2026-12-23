#pragma once

#include "te/net/base/noncopyable.h"

#include <condition_variable>
#include <mutex>

namespace te::net {

class CountDownLatch : public NonCopyable {
 public:
  explicit CountDownLatch(int count);

  void Wait();
  void CountDown();
  int GetCount() const;

 private:
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  int count_;
};

}  // namespace te::net
