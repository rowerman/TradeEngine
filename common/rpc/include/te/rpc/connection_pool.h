#pragma once

#include "te/coro/task.h"
#include "te/net/inet_address.h"
#include "te/rpc/rpc_client.h"
#include "te/rpc/types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace te::net {
class EventLoop;
}

namespace te::rpc {

struct ConnectionPoolOptions {
    // A positive interval starts active probes when health_check_method_id is
    // set. A non-positive interval disables periodic probing.
    std::chrono::milliseconds health_check_interval{1000};
    std::chrono::milliseconds health_check_timeout{500};

    // Probes call this server method with an empty payload. When empty, the
    // pool relies on RecordCallResult(), MarkHealthy(), and MarkUnhealthy().
    // When set, a non-positive health_check_timeout records probe failures
    // immediately without starting an RPC attempt.
    std::optional<std::uint32_t> health_check_method_id{};

    std::size_t unhealthy_threshold{3};
    std::size_t healthy_threshold{2};

    // Endpoint clients are always created with retry enabled and lazy connect;
    // enable_retry in this object is ignored.
    RpcClientOptions client_options{};
};

struct ConnectionPoolEndpointSnapshot {
    te::net::InetAddress address;
    bool healthy{true};
    std::size_t consecutive_failures{0};
    std::size_t consecutive_successes{0};
    bool health_probe_in_progress{false};
};

// A topology-sharded backend pool bound to one te::net::EventLoop.
//
// Threading contract:
// - Construct the pool on the thread that owns loop. All operations except
//   Stop() and destruction must be invoked on that loop thread. Callers using
//   several IO threads should create one independent pool per EventLoop/IO
//   thread, or submit pool operations to the owning EventLoop.
// - Stop() is idempotent, terminal, and may be called from any thread.
// - loop must remain alive until Stop() has returned, the pool has been
//   destroyed, and every ConnectionPool::Call() Task has completed.
//
// Each endpoint owns an RpcClient with lazy connection and automatic
// reconnection. Healthy endpoints are selected round-robin. If no endpoint is
// healthy, SelectClient() returns nullptr and Call() returns
// RpcStatus::kConnectionClosed.
class ConnectionPool final {
public:
    ConnectionPool(
        te::net::EventLoop* loop,
        std::vector<te::net::InetAddress> endpoints,
        ConnectionPoolOptions options = {});
    ~ConnectionPool();

    ConnectionPool(const ConnectionPool&) = delete;
    ConnectionPool& operator=(const ConnectionPool&) = delete;

    // Stops periodic probing and every endpoint client. May be called from any
    // thread and must be called before destroying the bound EventLoop.
    void Stop() noexcept;

    // These operations require the bound EventLoop thread.
    [[nodiscard]] std::shared_ptr<RpcClient> SelectClient();
    [[nodiscard]] std::size_t HealthyCount() const;
    [[nodiscard]] bool IsHealthy(std::size_t index) const;
    [[nodiscard]] std::vector<ConnectionPoolEndpointSnapshot>
    EndpointSnapshots() const;

    // Overrides the consecutive threshold state for one endpoint.
    void MarkHealthy(std::size_t index);
    void MarkUnhealthy(std::size_t index);
    void RecordCallResult(std::size_t index, RpcStatus status);

    // Selects one healthy endpoint and delegates the call to its RpcClient.
    // The returned call result is also recorded for health tracking. A
    // non-positive timeout returns kTimeout without starting an RPC attempt.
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
