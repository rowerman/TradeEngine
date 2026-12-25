#include "te/coro/thread_pool_executor.h"
#include "te/coro/sync_wait.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace te::coro {

namespace {

thread_local std::size_t g_pool_depth = 0;
thread_local const ThreadPoolExecutor* g_current_pool = nullptr;

class WorkerScope {
public:
    explicit WorkerScope(const ThreadPoolExecutor* pool) noexcept
        : prev_pool_(g_current_pool),
          prev_in_pool_(detail::CurrentThreadInPoolFlag()) {
        g_current_pool = pool;
        detail::CurrentThreadInPoolFlag() = true;
        ++g_pool_depth;
    }

    ~WorkerScope() {
        --g_pool_depth;
        detail::CurrentThreadInPoolFlag() = prev_in_pool_;
        g_current_pool = prev_pool_;
    }

    WorkerScope(const WorkerScope&) = delete;
    WorkerScope& operator=(const WorkerScope&) = delete;

private:
    const ThreadPoolExecutor* prev_pool_;
    bool prev_in_pool_;
};

std::size_t ResolveThreadCount(std::size_t requested) noexcept {
    if (requested != 0) {
        return requested;
    }
    return std::max<std::size_t>(1, std::thread::hardware_concurrency());
}

}  // namespace

ThreadPoolExecutor::ThreadPoolExecutor(std::size_t num_threads)
    : thread_count_(ResolveThreadCount(num_threads)) {
    workers_.reserve(thread_count_);
    try {
        for (std::size_t i = 0; i < thread_count_; ++i) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                ++active_workers_;
            }
            try {
                workers_.emplace_back([this]() { WorkerLoop(); });
            } catch (...) {
                std::lock_guard<std::mutex> lock(mu_);
                --active_workers_;
                throw;
            }
        }
    } catch (...) {
        Stop();
        throw;
    }
}

ThreadPoolExecutor::~ThreadPoolExecutor() { Stop(); }

void ThreadPoolExecutor::Post(std::function<void()> task) {
    if (!task) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_) {
            throw std::runtime_error("ThreadPoolExecutor is stopped");
        }
        queue_.push_back(std::move(task));
        // Notify while holding the lock so the notification cannot race with
        // Stop()/destructor teardown.
        cv_.notify_one();
    }
}

void ThreadPoolExecutor::Stop() noexcept {
    std::vector<std::thread> workers;
    const bool is_own_worker = (g_current_pool == this);
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopping_ = true;
        workers.swap(workers_);
        cv_.notify_all();
    }

    const auto self = std::this_thread::get_id();
    for (auto& worker : workers) {
        if (!worker.joinable()) {
            continue;
        }
        if (worker.get_id() == self) {
            worker.detach();
        } else {
            worker.join();
        }
    }

    // Ensure no worker (including one that detached itself during an in-worker
    // Stop()) still references `this` before an external Stop() or destructor
    // returns. Skip when invoked from one of this pool's own workers to avoid
    // waiting on ourselves.
    if (!is_own_worker) {
        std::unique_lock<std::mutex> lock(mu_);
        done_cv_.wait(lock, [this]() { return active_workers_ == 0; });
    }
}

bool ThreadPoolExecutor::IsCurrentThreadInPool() noexcept {
    return g_pool_depth > 0;
}

void ThreadPoolExecutor::WorkerLoop() noexcept {
    WorkerScope scope(this);
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                --active_workers_;
                if (active_workers_ == 0) {
                    // Notify while holding the lock so Stop()/destructor cannot
                    // destroy done_cv_ before notify_all() finishes.
                    done_cv_.notify_all();
                }
                return;
            }
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        task();
    }
}

}  // namespace te::coro
