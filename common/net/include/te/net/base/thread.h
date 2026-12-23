#pragma once

#include "te/net/base/noncopyable.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <sys/types.h>
#include <thread>

namespace te::net {

class Thread : public NonCopyable {
 public:
  using ThreadFunc = std::function<void()>;

  explicit Thread(ThreadFunc func, std::string name = std::string());
  ~Thread();

  void Start();
  void Join();

  bool Started() const noexcept {
    return started_.load(std::memory_order_acquire);
  }

  pid_t Tid() const noexcept;
  const std::string& Name() const noexcept;

  static int NumCreated() noexcept;

 private:
  struct State;

  std::thread thread_;
  std::shared_ptr<State> state_;
  std::atomic<bool> started_;
  std::atomic<bool> joined_;
};

}  // namespace te::net
