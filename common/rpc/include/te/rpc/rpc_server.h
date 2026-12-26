#pragma once

#include "te/coro/task.h"
#include "te/coro/thread_pool_executor.h"
#include "te/net/inet_address.h"
#include "te/rpc/rpc_channel.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace te::net {
class EventLoop;
}

namespace te::rpc {

struct RpcServerOptions {
    int io_threads{0};
    // A caller-provided pool takes precedence and must outlive the server.
    // Otherwise a positive count creates an internal pool owned by the server.
    te::coro::ThreadPoolExecutor* worker_pool{nullptr};
    std::size_t worker_threads{0};
    std::size_t max_frame_size{kMaxFrameSize};
    bool reuse_port{false};
    std::string name{"te_rpc_server"};
    std::chrono::milliseconds heartbeat_interval{0};
    std::chrono::milliseconds idle_timeout{0};
    std::size_t max_inflight_per_connection{0};
    std::size_t inflight_resume_watermark{0};
    std::size_t output_high_water_mark{0};
};

struct MethodOptions {
    // Offloading requires a configured worker pool; without one the method
    // runs on the connection's IO thread.
    bool offload_to_worker{false};
};

// Handlers may be invoked concurrently across server IO threads or workers
// and must be safe for concurrent calls.
using MethodHandler =
    std::function<te::coro::Task<RpcResult>(std::string payload)>;

class RpcServer final {
public:
    RpcServer(
        te::net::EventLoop* loop,
        const te::net::InetAddress& listen_addr,
        RpcServerOptions options = {});
    ~RpcServer();

    RpcServer(const RpcServer&) = delete;
    RpcServer& operator=(const RpcServer&) = delete;

    // Returns false for a null or duplicate handler, or after Start().
    [[nodiscard]] bool RegisterMethod(
        std::uint32_t method_id,
        MethodHandler handler);
    [[nodiscard]] bool RegisterMethod(
        std::uint32_t method_id,
        MethodHandler handler,
        MethodOptions method_options);

    // Non-fatal and idempotent. A failed bind/listen leaves the server
    // unstarted and allows registration and Start() to be retried.
    [[nodiscard]] bool Start(int* saved_errno = nullptr);

    // Rejects new admissions, drains all active handlers, then tears down the
    // server. Concurrent and repeated calls share one drain and are safe.
    // loop_ must be running when draining active tasks or switching threads.
    // Do not use SyncWait(StopAndDrain()) from loop_'s thread while tasks are
    // active or another drain is in flight, or from a TcpServer sub-loop IO
    // thread. Concurrent co_await StopAndDrain() waiters may resume on loop_.
    te::coro::Task<void> StopAndDrain();

    // Blocking form of StopAndDrain(). loop_ must be running when draining
    // active tasks. Do not call Stop() from loop_'s thread while tasks are
    // active or another drain is in flight, or from a TcpServer sub-loop IO
    // thread.
    void Stop() noexcept;

    [[nodiscard]] te::net::InetAddress LocalAddress() const noexcept;
    [[nodiscard]] bool IsStarted() const noexcept;
    [[nodiscard]] bool IsStopping() const noexcept;
    [[nodiscard]] std::size_t RegisteredMethodCount() const noexcept;
    [[nodiscard]] std::size_t ActiveTaskCount() const noexcept;
    [[nodiscard]] std::uint64_t IdleClosedCount() const noexcept;
    [[nodiscard]] std::size_t ActiveConnectionCount() const noexcept;

private:
    class Impl;

    std::unique_ptr<Impl> impl_;
};

}  // namespace te::rpc
