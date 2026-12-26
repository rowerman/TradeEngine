#include "te/rpc/rpc_channel.h"

#include "pending_call_table.h"
#include "te/coro/cancellation.h"
#include "te/net/event_loop.h"
#include "te/rpc/codec.h"
#include "te/rpc/event_loop_executor.h"

#include <atomic>
#include <chrono>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace te::rpc {
namespace {

constexpr std::uint8_t kInflightPaused = 1U;
constexpr std::uint8_t kOutputPaused = 2U;

std::uint64_t SteadyClockTick() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::uint8_t ResponseFlags(bool enable_crc32c) noexcept {
    return static_cast<std::uint8_t>(
        kFlagIsResponse |
        (enable_crc32c ? kFlagHasCrc32c : 0U));
}

}  // namespace

class RpcChannel::Impl final {
public:
    Impl(
        te::net::TcpConnectionPtr connection,
        EventLoopExecutor& executor,
        std::size_t max_frame_size)
        : codec_(max_frame_size),
          pending_(executor),
          connection_(std::move(connection)),
          last_active_tick_(SteadyClockTick()) {
        connection_->SetTcpNoDelay(true);
    }

    [[nodiscard]] bool Send(
        const RpcFrameHeader& header,
        std::string_view payload) {
        if (IsClosed()) {
            return false;
        }
        te::net::TcpConnectionPtr connection;
        {
            const std::lock_guard lock(connection_mu_);
            connection = connection_;
        }
        if (!connection || !connection->Connected()) {
            return false;
        }

        te::net::Buffer buffer;
        if (!codec_.Encode(header, payload, &buffer)) {
            return false;
        }
        connection->Send(&buffer);
        return !IsClosed() && connection->Connected();
    }

    void CloseWithStatus(RpcStatus status) noexcept {
        const int encoded_status =
            static_cast<int>(status) + 1;
        int expected = 0;
        if (!close_state_.compare_exchange_strong(
                expected,
                encoded_status,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return;
        }
        (void)pending_.FailAll(status);
    }

    [[nodiscard]] bool IsClosed() const noexcept {
        return close_state_.load(std::memory_order_acquire) != 0;
    }

    [[nodiscard]] bool IsCurrentConnection(
        const te::net::TcpConnectionPtr& conn) const noexcept {
        const std::lock_guard lock(connection_mu_);
        return conn && connection_.get() == conn.get();
    }

    void ReconcileReadState() noexcept {
        te::net::TcpConnectionPtr connection;
        {
            const std::lock_guard lock(connection_mu_);
            connection = connection_;
        }
        if (!connection || !connection->Connected()) {
            return;
        }

        const std::weak_ptr<RpcChannel> weak_self = owner_;
        try {
            connection->GetLoop()->RunInLoop(
                [weak_self, connection]() noexcept {
                    try {
                        const auto self = weak_self.lock();
                        if (!self || !connection->Connected()) {
                            return;
                        }
                        const bool should_pause =
                            self->impl_->pause_mask_.load(
                                std::memory_order_acquire) != 0;
                        if (should_pause) {
                            if (connection->IsReading()) {
                                connection->StopRead();
                                self->impl_->stop_read_count_.fetch_add(
                                    1,
                                    std::memory_order_relaxed);
                            }
                        } else if (!connection->IsReading()) {
                            connection->StartRead();
                            self->impl_->start_read_count_.fetch_add(
                                1,
                                std::memory_order_relaxed);
                        }
                    } catch (...) {
                    }
                });
        } catch (...) {
        }
    }

    [[nodiscard]] bool UpdateInflightPauseLocked(
        std::size_t inflight,
        std::size_t high_watermark,
        std::size_t low_watermark) noexcept {
        const auto current =
            pause_mask_.load(std::memory_order_acquire);
        const std::size_t effective_low =
            high_watermark > 0 && low_watermark >= high_watermark
            ? high_watermark - 1
            : low_watermark;
        const bool currently_paused =
            (current & kInflightPaused) != 0;
        const bool paused = high_watermark > 0 &&
            (inflight >= high_watermark ||
             (currently_paused &&
              high_watermark != 0 &&
              inflight > effective_low));
        const auto next = paused
            ? static_cast<std::uint8_t>(
                  current | kInflightPaused)
            : static_cast<std::uint8_t>(
                  current & ~kInflightPaused);
        if (next == current) {
            return false;
        }
        pause_mask_.store(next, std::memory_order_release);
        return (current != 0) != (next != 0);
    }

    void SetPauseReason(
        std::uint8_t reason,
        bool paused) {
        bool changed = false;
        bool read_state_changed = false;
        {
            const std::lock_guard lock(pause_state_mu_);
            const auto current =
                pause_mask_.load(std::memory_order_acquire);
            const auto next = paused
                ? static_cast<std::uint8_t>(current | reason)
                : static_cast<std::uint8_t>(current & ~reason);
            changed = next != current;
            read_state_changed =
                (current != 0) != (next != 0);
            if (changed) {
                pause_mask_.store(
                    next,
                    std::memory_order_release);
            }
        }
        if (read_state_changed) {
            ReconcileReadState();
        }
    }

    void SetOwner(const std::shared_ptr<RpcChannel>& owner) noexcept {
        owner_ = owner;
    }

    [[nodiscard]] std::optional<RpcStatus> ClosedStatus() const noexcept {
        const int state =
            close_state_.load(std::memory_order_acquire);
        if (state == 0) {
            return std::nullopt;
        }
        return static_cast<RpcStatus>(state - 1);
    }

    RpcCodec codec_;
    PendingCallTable pending_;
    mutable std::mutex connection_mu_;
    te::net::TcpConnectionPtr connection_;
    std::atomic<int> close_state_{0};
    std::atomic<std::uint64_t> next_req_id_{1};
    std::atomic<std::uint64_t> heartbeat_ping_count_{0};
    std::atomic<std::uint64_t> heartbeat_pong_count_{0};
    std::atomic<std::uint64_t> last_active_tick_{0};
    std::atomic<std::uint8_t> pause_mask_{0};
    std::mutex pause_state_mu_;
    std::size_t inflight_count_{0};
    std::weak_ptr<RpcChannel> owner_;
    std::atomic<std::uint64_t> stop_read_count_{0};
    std::atomic<std::uint64_t> start_read_count_{0};
    std::mutex handler_mu_;
    RequestHandler request_handler_;
};

std::shared_ptr<RpcChannel> RpcChannel::Create(
    te::net::TcpConnectionPtr connection,
    EventLoopExecutor& executor,
    std::size_t max_frame_size) {
    if (!connection) {
        throw std::invalid_argument(
            "RpcChannel requires a non-null TCP connection");
    }
    auto channel = std::shared_ptr<RpcChannel>(
        new RpcChannel(
            std::move(connection),
            executor,
            max_frame_size));
    channel->impl_->SetOwner(channel);
    return channel;
}

RpcChannel::RpcChannel(
    te::net::TcpConnectionPtr connection,
    EventLoopExecutor& executor,
    std::size_t max_frame_size)
    : impl_(std::make_unique<Impl>(
          std::move(connection),
          executor,
          max_frame_size)) {}

RpcChannel::~RpcChannel() noexcept = default;

void RpcChannel::SetRequestHandler(RequestHandler handler) {
    RequestHandler old;
    {
        const std::lock_guard lock(impl_->handler_mu_);
        old = std::move(impl_->request_handler_);
        impl_->request_handler_ = std::move(handler);
    }
}

void RpcChannel::OnMessage(
    const te::net::TcpConnectionPtr& conn,
    te::net::Buffer* buf) {
    te::net::TcpConnectionPtr connection;
    {
        const std::lock_guard lock(impl_->connection_mu_);
        connection = impl_->connection_;
    }
    if (!conn || conn.get() != connection.get()) {
        return;
    }

    impl_->last_active_tick_.store(
        SteadyClockTick(),
        std::memory_order_relaxed);
    if (impl_->IsClosed()) {
        return;
    }

    const DecodeStatus decode_status = impl_->codec_.OnMessage(
        conn,
        buf,
        [self = shared_from_this()](
            const RpcFrameHeader& header,
            std::string_view payload) {
            if (IsHeartbeat(header.flags)) {
                if (IsResponse(header.flags)) {
                    self->impl_->heartbeat_pong_count_.fetch_add(
                        1,
                        std::memory_order_relaxed);
                    return;
                }

                self->impl_->heartbeat_ping_count_.fetch_add(
                    1,
                    std::memory_order_relaxed);
                RpcFrameHeader response{};
                response.magic = kProtocolMagic;
                response.version = kProtocolVersion;
                response.flags = static_cast<std::uint8_t>(
                    kFlagIsHeartbeat |
                    kFlagIsResponse |
                    (HasCrc32c(header.flags)
                         ? kFlagHasCrc32c
                         : 0U));
                response.req_id = header.req_id;
                response.method_id = header.method_id;
                (void)self->SendFrame(response, payload);
                return;
            }

            if (IsResponse(header.flags)) {
                (void)self->impl_->pending_.CompleteResponse(
                    header.req_id,
                    RpcResponse{
                        static_cast<RpcStatus>(header.status),
                        std::string(payload)});
                return;
            }

            RequestHandler handler;
            {
                const std::lock_guard lock(
                    self->impl_->handler_mu_);
                handler = self->impl_->request_handler_;
            }
            if (handler) {
                handler(header, payload);
            }
        });

    if (ShouldForceClose(decode_status)) {
        impl_->CloseWithStatus(ToRpcStatus(decode_status));
    }
}

void RpcChannel::OnClose(const te::net::TcpConnectionPtr& conn) {
    if (!conn) {
        return;
    }
    te::net::TcpConnectionPtr released;
    {
        const std::lock_guard lock(impl_->connection_mu_);
        if (impl_->connection_.get() == conn.get()) {
            released = std::move(impl_->connection_);
        }
    }
    if (!released) {
        return;
    }
    impl_->CloseWithStatus(RpcStatus::kConnectionClosed);
}

bool RpcChannel::SendFrame(
    const RpcFrameHeader& header,
    std::string_view payload) {
    return impl_->Send(header, payload);
}

bool RpcChannel::SendResponse(
    std::uint64_t req_id,
    std::uint32_t method_id,
    RpcStatus status,
    std::string_view payload,
    bool enable_crc32c) {
    RpcFrameHeader header{};
    header.magic = kProtocolMagic;
    header.version = kProtocolVersion;
    header.flags = ResponseFlags(enable_crc32c);
    header.status = static_cast<std::uint16_t>(status);
    header.req_id = req_id;
    header.method_id = method_id;
    return SendFrame(header, payload);
}

bool RpcChannel::SendHeartbeat(
    std::uint64_t req_id,
    std::string_view payload,
    bool enable_crc32c) {
    RpcFrameHeader header{};
    header.magic = kProtocolMagic;
    header.version = kProtocolVersion;
    header.flags = static_cast<std::uint8_t>(
        kFlagIsHeartbeat |
        (enable_crc32c ? kFlagHasCrc32c : 0U));
    header.req_id = req_id;
    return SendFrame(header, payload);
}

te::coro::Task<RpcResult> RpcChannel::Call(
    std::uint32_t method_id,
    std::string payload,
    CallOptions options) {
    return CallImpl(
        shared_from_this(),
        method_id,
        std::move(payload),
        std::move(options));
}

te::coro::Task<RpcResult> RpcChannel::CallImpl(
    std::shared_ptr<RpcChannel> channel,
    std::uint32_t method_id,
    std::string payload,
    CallOptions options) {
    if (payload.size() >
        channel->impl_->codec_.MaxFrameSize() -
            kFrameHeaderSize) {
        co_return RpcResult{RpcStatus::kBadRequest, {}};
    }

    te::net::TcpConnectionPtr connection;
    {
        const std::lock_guard lock(
            channel->impl_->connection_mu_);
        connection = channel->impl_->connection_;
    }
    if (const auto close_status =
            channel->impl_->ClosedStatus()) {
        co_return RpcResult{*close_status, {}};
    }
    if (!connection || !connection->Connected()) {
        co_return RpcResult{RpcStatus::kConnectionClosed, {}};
    }

    const std::uint64_t req_id =
        channel->impl_->next_req_id_.fetch_add(
            1,
            std::memory_order_relaxed);
    const bool enable_crc32c = options.enable_crc32c;
    std::function<void()> start_send =
        [channel, req_id, method_id, enable_crc32c,
         payload = std::move(payload)]() {
            RpcFrameHeader header{};
            header.magic = kProtocolMagic;
            header.version = kProtocolVersion;
            header.flags =
                enable_crc32c ? kFlagHasCrc32c : 0U;
            header.req_id = req_id;
            header.method_id = method_id;
            if (!channel->impl_->Send(header, payload)) {
                throw RpcError(RpcStatus::kConnectionClosed);
            }
        };

    try {
        RpcResponse response = co_await AwaitCall(
            channel->impl_->pending_,
            req_id,
            options.timeout,
            options.stop_token,
            std::move(start_send));
        co_return RpcResult{
            response.status,
            std::move(response.payload)};
    } catch (const te::coro::OperationCancelled&) {
        co_return RpcResult{RpcStatus::kCancelled, {}};
    } catch (const RpcError& error) {
        if (const auto close_status =
                channel->impl_->ClosedStatus()) {
            co_return RpcResult{*close_status, {}};
        }
        co_return RpcResult{error.status(), {}};
    }
}

bool RpcChannel::IsClosed() const noexcept {
    return impl_->IsClosed();
}

std::size_t RpcChannel::PendingCount() const noexcept {
    return impl_->pending_.Size();
}

std::uint64_t RpcChannel::LastActiveTick() const noexcept {
    return impl_->last_active_tick_.load(
        std::memory_order_relaxed);
}

std::chrono::milliseconds
RpcChannel::IdleDuration() const noexcept {
    const std::uint64_t now = SteadyClockTick();
    const std::uint64_t last_active =
        impl_->last_active_tick_.load(
            std::memory_order_relaxed);
    if (now <= last_active) {
        return std::chrono::milliseconds{0};
    }
    return std::chrono::duration_cast<
        std::chrono::milliseconds>(
        std::chrono::nanoseconds{now - last_active});
}

std::uint64_t RpcChannel::HeartbeatPingCount() const noexcept {
    return impl_->heartbeat_ping_count_.load(
        std::memory_order_relaxed);
}

std::uint64_t RpcChannel::HeartbeatPongCount() const noexcept {
    return impl_->heartbeat_pong_count_.load(
        std::memory_order_relaxed);
}

std::uint64_t RpcChannel::NextRequestId() const noexcept {
    return impl_->next_req_id_.load(std::memory_order_relaxed);
}

std::size_t RpcChannel::IncrementInflight(
    std::size_t high_watermark,
    std::size_t low_watermark) noexcept {
    std::size_t count = 0;
    try {
        bool read_state_changed = false;
        {
            const std::lock_guard lock(impl_->pause_state_mu_);
            if (impl_->inflight_count_ !=
                std::numeric_limits<std::size_t>::max()) {
                ++impl_->inflight_count_;
            }
            count = impl_->inflight_count_;
            read_state_changed =
                impl_->UpdateInflightPauseLocked(
                    count,
                    high_watermark,
                    low_watermark);
        }
        if (read_state_changed) {
            impl_->ReconcileReadState();
        }
    } catch (...) {
    }
    return count;
}

std::size_t RpcChannel::DecrementInflight(
    std::size_t high_watermark,
    std::size_t low_watermark) noexcept {
    std::size_t count = 0;
    try {
        bool read_state_changed = false;
        {
            const std::lock_guard lock(impl_->pause_state_mu_);
            if (impl_->inflight_count_ > 0) {
                --impl_->inflight_count_;
            }
            count = impl_->inflight_count_;
            read_state_changed =
                impl_->UpdateInflightPauseLocked(
                    count,
                    high_watermark,
                    low_watermark);
        }
        if (read_state_changed) {
            impl_->ReconcileReadState();
        }
    } catch (...) {
    }
    return count;
}

void RpcChannel::UpdateInflightBackpressure(
    std::size_t inflight,
    std::size_t high_watermark,
    std::size_t low_watermark) noexcept {
    try {
        bool read_state_changed = false;
        {
            const std::lock_guard lock(impl_->pause_state_mu_);
            impl_->inflight_count_ = inflight;
            read_state_changed =
                impl_->UpdateInflightPauseLocked(
                    inflight,
                    high_watermark,
                    low_watermark);
        }
        if (read_state_changed) {
            impl_->ReconcileReadState();
        }
    } catch (...) {
    }
}

void RpcChannel::OnOutputHighWaterMark(
    const te::net::TcpConnectionPtr& conn,
    std::size_t buffered_bytes) {
    if (buffered_bytes == 0 ||
        !impl_->IsCurrentConnection(conn)) {
        return;
    }
    impl_->SetPauseReason(kOutputPaused, true);
}

void RpcChannel::OnOutputWriteComplete(
    const te::net::TcpConnectionPtr& conn) {
    if (!impl_->IsCurrentConnection(conn)) {
        return;
    }
    impl_->SetPauseReason(kOutputPaused, false);
}

bool RpcChannel::IsReadPaused() const noexcept {
    return impl_->pause_mask_.load(
               std::memory_order_acquire) != 0;
}

std::uint64_t RpcChannel::StopReadCount() const noexcept {
    return impl_->stop_read_count_.load(
        std::memory_order_relaxed);
}

std::uint64_t RpcChannel::StartReadCount() const noexcept {
    return impl_->start_read_count_.load(
        std::memory_order_relaxed);
}

te::net::TcpConnectionPtr RpcChannel::Connection() const noexcept {
    const std::lock_guard lock(impl_->connection_mu_);
    return impl_->connection_;
}

}  // namespace te::rpc
