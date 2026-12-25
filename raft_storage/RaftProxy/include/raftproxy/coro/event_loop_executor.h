#ifndef RAFTPROXY_CORO_EVENT_LOOP_EXECUTOR_H_
#define RAFTPROXY_CORO_EVENT_LOOP_EXECUTOR_H_

#include <coroutine>
#include <functional>

#include "te/coro/executor.h"

namespace raftkv {
class EventLoop;
}  // namespace raftkv

namespace raftproxy {

// Thin te::coro::Executor adapter backed by a non-owning raftkv::EventLoop*.
// The bound EventLoop must outlive this executor and all queued work.
class EventLoopExecutor final : public te::coro::Executor {
 public:
  // Throws std::invalid_argument if `loop` is null.
  explicit EventLoopExecutor(raftkv::EventLoop* loop);

  EventLoopExecutor(const EventLoopExecutor&) = delete;
  EventLoopExecutor& operator=(const EventLoopExecutor&) = delete;

  // Schedules `task` onto the bound EventLoop thread via QueueInLoop.
  // Empty tasks are treated as a no-op.
  // Note: if QueueInLoop throws in Wakeup() after enqueueing `task`, the task
  // may remain queued and run later on the loop thread; callers that catch
  // exceptions from Post() should ensure single-shot/idempotent completion.
  void Post(std::function<void()> task) override;

  // Schedules resumption of a suspended coroutine handle on the bound
  // EventLoop thread, ignoring null, noop, and already-completed handles.
  void Resume(std::coroutine_handle<> h) override;

  // Returns true if called from the bound EventLoop thread.
  [[nodiscard]] bool IsInExecutorThread() const noexcept;

  // Returns the underlying non-owning EventLoop pointer (never null).
  [[nodiscard]] raftkv::EventLoop* loop() const noexcept { return loop_; }

 private:
  raftkv::EventLoop* loop_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_CORO_EVENT_LOOP_EXECUTOR_H_
