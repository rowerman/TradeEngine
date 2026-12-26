#pragma once

#include "te/coro/thread_pool_executor.h"
#include "te/net/inet_address.h"
#include "te/rpc/rpc_channel.h"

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

    // Destructor-support helper, not the F2.3 graceful stop protocol.
    // Call only after clients have quiesced. When suspended tasks exist, call
    // it from outside loop_'s thread. loop_ must be running in either case.
    void Stop() noexcept;

    [[nodiscard]] te::net::InetAddress LocalAddress() const noexcept;
    [[nodiscard]] bool IsStarted() const noexcept;
    [[nodiscard]] std::size_t RegisteredMethodCount() const noexcept;
    [[nodiscard]] std::size_t ActiveTaskCount() const noexcept;

private:
    class Impl;

    std::unique_ptr<Impl> impl_;
};

}  // namespace te::rpc
