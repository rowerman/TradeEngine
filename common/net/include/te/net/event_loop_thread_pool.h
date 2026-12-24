#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/callbacks.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace te::net {

class EventLoop;
class EventLoopThread;

// Manages a pool of worker EventLoopThreads dispatched in round-robin or by
// hash. When num_threads == 0, all operations degrade to base_loop_.
class EventLoopThreadPool : public NonCopyable {
 public:
  using ThreadInitCallback = te::net::ThreadInitCallback;

  EventLoopThreadPool(EventLoop* base_loop, const std::string& name_arg);
  ~EventLoopThreadPool();

  void SetThreadNum(int num_threads) noexcept {
    num_threads_ = num_threads > 0 ? num_threads : 0;
  }

  void Start(const ThreadInitCallback& cb = ThreadInitCallback());

  // Valid after calling Start().
  // Round-robin across worker loops, or base_loop_ if no worker threads exist.
  EventLoop* GetNextLoop();

  // Returns a deterministic loop for a given hash code.
  EventLoop* GetLoopForHash(size_t hash_code);

  // Returns all worker loops, or {base_loop_} if no worker threads exist.
  std::vector<EventLoop*> GetAllLoops();

  // Queues `cb` on the worker thread owning `loop` if it is still running.
  // Returns false if not started, `loop` is base_loop_ or unknown, or the
  // worker is exiting/exited.
  bool QueueOnWorkerIfRunning(EventLoop* loop, std::function<void()> cb);

  // Posts a FIFO barrier onto every still-running worker loop and waits until
  // each worker has processed all previously queued functors (or exited).
  void DrainWorkers();

  bool Started() const noexcept { return started_; }
  const std::string& Name() const noexcept { return name_; }

 private:
  EventLoop* base_loop_;
  std::string name_;
  bool started_;
  int num_threads_;
  size_t next_;
  std::vector<std::unique_ptr<EventLoopThread>> threads_;
  std::vector<EventLoop*> loops_;
};

}  // namespace te::net
