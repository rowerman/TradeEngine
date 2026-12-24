#pragma once

#include "te/coro/executor.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace te::coro {

// Fixed-size multi-threaded Executor backed by a shared FIFO task queue.
//
// Thread safety: `Post`, `Stop`, `ThreadCount`, and `IsCurrentThreadInPool`
// are safe to call concurrently from multiple threads. External synchronization
// is still required if a caller destroys the executor concurrently with calls
// to `Post` or an in-flight `Stop`.
class ThreadPoolExecutor final : public Executor {
public:
    // Constructs a pool with `num_threads` worker threads.
    // When `num_threads == 0`, falls back to
    // `std::max<std::size_t>(1, std::thread::hardware_concurrency())`.
    // If spawning a worker thread throws, all already-started workers are
    // stopped and joined before the exception propagates.
    explicit ThreadPoolExecutor(std::size_t num_threads = 0);

    // Automatically calls `Stop()` to drain queued tasks and wait for workers
    // to exit.
    ~ThreadPoolExecutor() override;

    ThreadPoolExecutor(const ThreadPoolExecutor&) = delete;
    ThreadPoolExecutor& operator=(const ThreadPoolExecutor&) = delete;
    ThreadPoolExecutor(ThreadPoolExecutor&&) = delete;
    ThreadPoolExecutor& operator=(ThreadPoolExecutor&&) = delete;

    // Enqueues `task` for execution on a worker thread.
    //
    // Empty `std::function<void()>` tasks are silently ignored.
    //
    // Strong exception guarantee: if the pool is already stopping, throws
    // `std::runtime_error("ThreadPoolExecutor is stopped")` without modifying
    // the queue. If enqueueing throws (e.g., `std::bad_alloc`), the queue
    // remains unchanged.
    //
    // Tasks should handle their own exceptions; an uncaught exception escaping
    // `task()` terminates the process (matching `std::thread` semantics).
    void Post(std::function<void()> task) override;

    // Initiates graceful shutdown, drains all already-enqueued tasks, and waits
    // for worker threads to exit.
    //
    // Idempotent: may safely be called multiple times.
    // Self-join safe: if invoked from a worker thread belonging to this pool,
    // that worker detaches itself and joins the other workers instead of
    // attempting to join itself; any later external `Stop()` (including the
    // destructor) waits until all detached workers have exited `WorkerLoop`.
    void Stop() noexcept;

    // Returns the number of worker threads configured for this pool.
    [[nodiscard]] std::size_t ThreadCount() const noexcept {
        return thread_count_;
    }

    // Returns true if the calling thread is currently running inside any
    // `ThreadPoolExecutor` worker loop.
    [[nodiscard]] static bool IsCurrentThreadInPool() noexcept;

private:
    void WorkerLoop() noexcept;

    std::size_t thread_count_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    std::size_t active_workers_ = 0;
    bool stopping_ = false;
};

}  // namespace te::coro
