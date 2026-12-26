#pragma once

#include "te/coro/task.h"
#include "te/net/tcp_connection.h"
#include "te/rpc/protocol.h"
#include "te/rpc/types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace te::rpc {

class EventLoopExecutor;

struct RpcResult {
    RpcStatus status{RpcStatus::kOk};
    std::string payload{};
};

class RpcChannel final
    : public std::enable_shared_from_this<RpcChannel> {
public:
    using RequestHandler =
        std::function<void(const RpcFrameHeader& header,
                           std::string_view payload)>;

    [[nodiscard]] static std::shared_ptr<RpcChannel> Create(
        te::net::TcpConnectionPtr connection,
        EventLoopExecutor& executor,
        std::size_t max_frame_size = kMaxFrameSize);

    ~RpcChannel() noexcept;

    RpcChannel(const RpcChannel&) = delete;
    RpcChannel& operator=(const RpcChannel&) = delete;

    void SetRequestHandler(RequestHandler handler);

    void OnMessage(
        const te::net::TcpConnectionPtr& conn,
        te::net::Buffer* buf);
    void OnClose(const te::net::TcpConnectionPtr& conn);

    [[nodiscard]] bool SendFrame(
        const RpcFrameHeader& header,
        std::string_view payload);
    [[nodiscard]] bool SendResponse(
        std::uint64_t req_id,
        std::uint32_t method_id,
        RpcStatus status,
        std::string_view payload,
        bool enable_crc32c = true);
    [[nodiscard]] bool SendHeartbeat(
        std::uint64_t req_id = 0,
        std::string_view payload = {},
        bool enable_crc32c = true);

    [[nodiscard]] te::coro::Task<RpcResult> Call(
        std::uint32_t method_id,
        std::string payload,
        CallOptions options = {});

    [[nodiscard]] bool IsClosed() const noexcept;
    [[nodiscard]] std::size_t PendingCount() const noexcept;
    [[nodiscard]] std::uint64_t LastActiveTick() const noexcept;
    [[nodiscard]] std::chrono::milliseconds IdleDuration() const noexcept;
    [[nodiscard]] std::uint64_t HeartbeatPingCount() const noexcept;
    [[nodiscard]] std::uint64_t HeartbeatPongCount() const noexcept;
    [[nodiscard]] std::uint64_t NextRequestId() const noexcept;
    [[nodiscard]] std::size_t IncrementInflight(
        std::size_t high_watermark,
        std::size_t low_watermark) noexcept;
    [[nodiscard]] std::size_t DecrementInflight(
        std::size_t high_watermark,
        std::size_t low_watermark) noexcept;
    void UpdateInflightBackpressure(
        std::size_t inflight,
        std::size_t high_watermark,
        std::size_t low_watermark) noexcept;
    void OnOutputHighWaterMark(
        const te::net::TcpConnectionPtr& conn,
        std::size_t buffered_bytes);
    void OnOutputWriteComplete(
        const te::net::TcpConnectionPtr& conn);
    [[nodiscard]] bool IsReadPaused() const noexcept;
    [[nodiscard]] std::uint64_t StopReadCount() const noexcept;
    [[nodiscard]] std::uint64_t StartReadCount() const noexcept;
    // Returns a snapshot of the active connection. Closing releases this
    // ownership so the TCP socket can be destroyed; an empty pointer may be
    // returned after close.
    [[nodiscard]] te::net::TcpConnectionPtr Connection() const noexcept;

private:
    class Impl;

    RpcChannel(
        te::net::TcpConnectionPtr connection,
        EventLoopExecutor& executor,
        std::size_t max_frame_size);

    [[nodiscard]] static te::coro::Task<RpcResult> CallImpl(
        std::shared_ptr<RpcChannel> channel,
        std::uint32_t method_id,
        std::string payload,
        CallOptions options);

    std::unique_ptr<Impl> impl_;
};

}  // namespace te::rpc
