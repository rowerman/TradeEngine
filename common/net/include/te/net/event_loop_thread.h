#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/base/thread.h"
#include "te/net/callbacks.h"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>

namespace te::net {

class EventLoop;

// Owns a dedicated thread running a single EventLoop.
// Safe to destroy whether StartLoop() was called or not, and safe against
// concurrent loop->Quit() calls during destruction.
class EventLoopThread : public NonCopyable {
 public:
  using ThreadInitCallback = te::net::ThreadInitCallback;

  explicit EventLoopThread(const ThreadInitCallback& cb = ThreadInitCallback(),
                           const std::string& name = std::string());
  ~EventLoopThread();

  // Starts the thread and blocks until its EventLoop initialization finishes.
  // Returns nullptr if the init callback threw an exception or the loop exited
  // before StartLoop() returned (for example, if the init callback called
  // loop->Quit()).
  // Must be called at most once.
  EventLoop* StartLoop();

  // Queues `cb` on the worker EventLoop if it is still running.
  // Returns false if not started, already exiting, or already exited.
  bool QueueIfRunning(std::function<void()> cb);

 private:
  void ThreadFunc();

  EventLoop* loop_;
  bool exiting_;
  bool init_done_;
  Thread thread_;
  std::mutex mutex_;
  std::condition_variable cond_;
  ThreadInitCallback callback_;
};

}  // namespace te::net
