#pragma once

#include "te/coro/task.h"
#include "te/net/inet_address.h"
#include "te/rpc/rpc_channel.h"
#include "te/rpc/types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace te::net {
class EventLoop;
}

namespace te::rpc {

struct RpcClientOptions {
    std::string name{"te_rpc_client"};
    std::size_t max_frame_size{kMaxFrameSize};

    // Enables automatic reconnect after an established connection is lost.
    // Connection attempts and retry-backoff parameters are controlled by
    // TcpClient's internal Connector. This option only forwards to
    // TcpClient::EnableRetry() and does not customize those parameters.
    bool enable_retry{true};

    // A positive interval enables heartbeat frames on the active connection.
    std::chrono::milliseconds heartbeat_interval{0};
    CallOptions default_call_options{};
};

// Manages one RPC backend connection. Calls lazily connect and may be invoked
// from any thread while loop remains alive. All Call() tasks/coroutines must
// complete or be destroyed before destroying the EventLoop because Call()
// retains this client's implementation and TcpClient. Stop() is idempotent and
// terminal: it interrupts active calls, prevents reconnection, and may be
// invoked off the loop thread.
class RpcClient final {
public:
    RpcClient(
        te::net::EventLoop* loop,
        const te::net::InetAddress& server_addr,
        RpcClientOptions options = {});
    ~RpcClient();

    RpcClient(const RpcClient&) = delete;
    RpcClient& operator=(const RpcClient&) = delete;

    // Starts connecting immediately. Repeated calls are ignored, including
    // calls made after Stop().
    void Connect() noexcept;

    void Stop() noexcept;

    [[nodiscard]] te::coro::Task<RpcResult> Call(
        std::uint32_t method_id,
        std::string payload);

    [[nodiscard]] te::coro::Task<RpcResult> Call(
        std::uint32_t method_id,
        std::string payload,
        CallOptions options);

private:
    class Impl;

    std::shared_ptr<Impl> impl_;
};

}  // namespace te::rpc
