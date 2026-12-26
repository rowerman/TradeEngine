#include "te/rpc/rpc_channel.h"

#include "te/coro/cancellation.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/coro/when_all.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_client.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"
#include "te/rpc/codec.h"
#include "te/rpc/event_loop_executor.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using te::rpc::CallOptions;
using te::rpc::RpcChannel;
using te::rpc::RpcFrameHeader;
using te::rpc::RpcResult;
using te::rpc::RpcStatus;

class Event {
public:
    void Signal() noexcept {
        const std::lock_guard lock(mu_);
        signaled_ = true;
        cv_.notify_all();
    }

    [[nodiscard]] bool WaitFor(
        std::chrono::milliseconds timeout) noexcept {
        std::unique_lock lock(mu_);
        return cv_.wait_for(
            lock,
            timeout,
            [this]() { return signaled_; });
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool signaled_{false};
};

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr,
            "rpc_channel_test failed: %s\n",
            message);
        return false;
    }
    return true;
}

bool ReadExact(
    int fd,
    std::size_t size,
    te::net::Buffer* out) {
    while (out->ReadableBytes() < size) {
        pollfd descriptor{fd, POLLIN, 0};
        int ready = 0;
        do {
            ready = ::poll(&descriptor, 1, 10000);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0 || (descriptor.revents & POLLIN) == 0) {
            return false;
        }

        std::array<char, 256> received{};
        const std::size_t remaining =
            size - out->ReadableBytes();
        const ssize_t count = ::recv(
            fd,
            received.data(),
            std::min(remaining, received.size()),
            0);
        if (count <= 0) {
            return false;
        }
        out->Append(received.data(), static_cast<std::size_t>(count));
    }
    return true;
}

template <typename Predicate>
bool WaitUntil(
    Predicate&& predicate,
    std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    for (;;) {
        if (predicate()) {
            return true;
        }
        if (Clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds{1});
    }
}

class TestDeadline {
public:
    explicit TestDeadline(const char* name)
        : thread_([this, name]() {
              std::unique_lock lock(mu_);
              if (!cv_.wait_for(
                      lock,
                      std::chrono::seconds{60},
                      [this]() { return finished_; })) {
                  std::fprintf(
                      stderr,
                      "rpc_channel_test timed out: %s\n",
                      name);
                  std::_Exit(1);
              }
          }) {}

    ~TestDeadline() {
        {
            const std::lock_guard lock(mu_);
            finished_ = true;
        }
        cv_.notify_one();
    }

    TestDeadline(const TestDeadline&) = delete;
    TestDeadline& operator=(const TestDeadline&) = delete;

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool finished_{false};
    std::jthread thread_;
};

void DestroyServerInLoop(
    te::net::EventLoop* loop,
    std::unique_ptr<te::net::TcpServer>& server) {
    Event destroyed;
    loop->RunInLoop([&]() {
        server.reset();
        destroyed.Signal();
    });
    if (!destroyed.WaitFor(std::chrono::seconds{10})) {
        std::fprintf(
            stderr,
            "rpc_channel_test timed out destroying server\n");
        std::_Exit(1);
    }
}

class LoopbackFixture {
public:
    LoopbackFixture(
        te::net::EventLoop* server_loop,
        te::net::EventLoop* client_loop,
        te::rpc::EventLoopExecutor& server_executor,
        te::rpc::EventLoopExecutor& client_executor)
        : server_loop_(server_loop),
          client_loop_(client_loop),
          server_executor_(server_executor),
          client_executor_(client_executor) {
        Event started;
        server_loop_->RunInLoop([&]() {
            server_ = std::make_unique<te::net::TcpServer>(
                server_loop_,
                te::net::InetAddress(0, true, false),
                "RpcChannelTestServer");
            server_->SetConnectionCallback(
                [this](const te::net::TcpConnectionPtr& conn) {
                    HandleServerConnection(conn);
                });
            server_->SetMessageCallback(
                [this](
                    const te::net::TcpConnectionPtr& conn,
                    te::net::Buffer* buf,
                    te::net::Timestamp) {
                    auto channel = ServerChannel();
                    if (channel) {
                        channel->OnMessage(conn, buf);
                    }
                });
            healthy_.store(
                server_->Start(),
                std::memory_order_release);
            if (healthy_.load(std::memory_order_acquire)) {
                port_ = server_->LocalAddress().Port();
            }
            started.Signal();
        });
        if (!started.WaitFor(std::chrono::seconds{10})) {
            healthy_.store(false, std::memory_order_release);
            return;
        }
        if (!healthy_.load(std::memory_order_acquire)) {
            return;
        }

        client_ = std::make_unique<te::net::TcpClient>(
            client_loop_,
            te::net::InetAddress("127.0.0.1", port_, false),
            "RpcChannelTestClient");
        client_->SetConnectionCallback(
            [this](const te::net::TcpConnectionPtr& conn) {
                HandleClientConnection(conn);
            });
        client_->SetMessageCallback(
            [this](
                const te::net::TcpConnectionPtr& conn,
                te::net::Buffer* buf,
                te::net::Timestamp) {
                auto channel = ClientChannel();
                if (channel) {
                    channel->OnMessage(conn, buf);
                }
            });
        client_->Connect();
        if (!WaitUntil(
                [this]() {
                    return server_connected_.load(
                               std::memory_order_acquire) == 1 &&
                           client_connected_.load(
                               std::memory_order_acquire) == 1;
                },
                std::chrono::seconds{10})) {
            healthy_.store(false, std::memory_order_release);
        }
    }

    ~LoopbackFixture() {
        if (client_) {
            client_->Stop();
            auto connection = ClientConnection();
            if (connection) {
                connection->ForceClose();
            }
        } else {
            auto connection = ServerConnection();
            if (connection) {
                connection->ForceClose();
            }
        }

        (void)WaitUntil(
            [this]() {
                return client_disconnected_.load(
                           std::memory_order_acquire) == 1 &&
                       server_disconnected_.load(
                           std::memory_order_acquire) == 1;
            },
            std::chrono::seconds{10});

        {
            std::shared_ptr<RpcChannel> channel;
            {
                const std::lock_guard lock(channels_mu_);
                channel = std::move(client_channel_);
            }
        }
        {
            std::shared_ptr<RpcChannel> channel;
            {
                const std::lock_guard lock(channels_mu_);
                channel = std::move(server_channel_);
            }
        }
        {
            const std::lock_guard lock(channels_mu_);
            client_connection_.reset();
            server_connection_.reset();
        }

        client_.reset();
        if (server_) {
            DestroyServerInLoop(server_loop_, server_);
        }
    }

    LoopbackFixture(const LoopbackFixture&) = delete;
    LoopbackFixture& operator=(const LoopbackFixture&) = delete;

    [[nodiscard]] bool Healthy() const noexcept {
        return healthy_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::shared_ptr<RpcChannel> ServerChannel() const {
        const std::lock_guard lock(channels_mu_);
        return server_channel_;
    }

    [[nodiscard]] std::shared_ptr<RpcChannel> ClientChannel() const {
        const std::lock_guard lock(channels_mu_);
        return client_channel_;
    }

    [[nodiscard]] te::net::TcpConnectionPtr ServerConnection() const {
        const std::lock_guard lock(channels_mu_);
        return server_connection_.lock();
    }

    [[nodiscard]] te::net::TcpConnectionPtr ClientConnection() const {
        const std::lock_guard lock(channels_mu_);
        return client_connection_.lock();
    }

private:
    void HandleServerConnection(
        const te::net::TcpConnectionPtr& conn) {
        if (conn->Connected()) {
            auto channel = RpcChannel::Create(
                conn,
                server_executor_);
            {
                const std::lock_guard lock(channels_mu_);
                server_channel_ = std::move(channel);
                server_connection_ = conn;
            }
            server_connected_.store(1, std::memory_order_release);
            return;
        }

        if (conn->Disconnected()) {
            auto channel = ServerChannel();
            if (channel) {
                channel->OnClose(conn);
            }
            server_disconnected_.store(
                1,
                std::memory_order_release);
        }
    }

    void HandleClientConnection(
        const te::net::TcpConnectionPtr& conn) {
        if (conn->Connected()) {
            auto channel = RpcChannel::Create(
                conn,
                client_executor_);
            {
                const std::lock_guard lock(channels_mu_);
                client_channel_ = std::move(channel);
                client_connection_ = conn;
            }
            client_connected_.store(1, std::memory_order_release);
            return;
        }

        if (conn->Disconnected()) {
            auto channel = ClientChannel();
            if (channel) {
                channel->OnClose(conn);
            }
            client_disconnected_.store(
                1,
                std::memory_order_release);
        }
    }

    te::net::EventLoop* server_loop_;
    te::net::EventLoop* client_loop_;
    te::rpc::EventLoopExecutor& server_executor_;
    te::rpc::EventLoopExecutor& client_executor_;
    std::unique_ptr<te::net::TcpServer> server_;
    std::unique_ptr<te::net::TcpClient> client_;
    std::uint16_t port_{0};
    std::atomic<bool> healthy_{true};
    std::atomic<int> server_connected_{0};
    std::atomic<int> client_connected_{0};
    std::atomic<int> server_disconnected_{0};
    std::atomic<int> client_disconnected_{0};
    mutable std::mutex channels_mu_;
    std::shared_ptr<RpcChannel> server_channel_;
    std::shared_ptr<RpcChannel> client_channel_;
    std::weak_ptr<te::net::TcpConnection> server_connection_;
    std::weak_ptr<te::net::TcpConnection> client_connection_;
};

class Fd {
public:
    explicit Fd(int fd) noexcept : fd_(fd) {}
    ~Fd() {
        Close();
    }

    void Close() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;

    [[nodiscard]] int Get() const noexcept { return fd_; }
    [[nodiscard]] int Release() noexcept {
        return std::exchange(fd_, -1);
    }

private:
    int fd_;
};

bool GetSocketOption(int fd, int* value) {
    socklen_t length = sizeof(*value);
    return ::getsockopt(
               fd,
               IPPROTO_TCP,
               TCP_NODELAY,
               value,
               &length) == 0 &&
           length == sizeof(*value);
}

bool TestDefaultTcpNoDelay() {
    TestDeadline deadline{"default TCP_NODELAY"};
    Fd listener(
        ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!Check(listener.Get() >= 0, "create listener socket")) {
        return false;
    }

    int reuse = 1;
    if (!Check(
            ::setsockopt(
                listener.Get(),
                SOL_SOCKET,
                SO_REUSEADDR,
                &reuse,
                sizeof(reuse)) == 0,
            "set SO_REUSEADDR")) {
        return false;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (!Check(
            ::bind(
                listener.Get(),
                reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)) == 0,
            "bind loopback listener")) {
        return false;
    }
    if (!Check(
            ::listen(listener.Get(), 1) == 0,
            "listen on loopback")) {
        return false;
    }

    socklen_t address_length = sizeof(address);
    if (!Check(
            ::getsockname(
                listener.Get(),
                reinterpret_cast<sockaddr*>(&address),
                &address_length) == 0,
            "discover loopback listener port")) {
        return false;
    }

    Fd client(
        ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!Check(client.Get() >= 0, "create loopback client")) {
        return false;
    }
    if (!Check(
            ::connect(
                client.Get(),
                reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)) == 0,
            "connect loopback client")) {
        return false;
    }

    Fd accepted(
        ::accept4(
            listener.Get(),
            nullptr,
            nullptr,
            SOCK_CLOEXEC));
    if (!Check(accepted.Get() >= 0, "accept loopback connection")) {
        return false;
    }

    te::net::EventLoopThread loop_thread(
        nullptr,
        "RpcChannelNoDelay");
    te::net::EventLoop* loop = loop_thread.StartLoop();
    te::rpc::EventLoopExecutor executor(loop);
    const int accepted_fd = accepted.Get();
    auto connection = std::make_shared<te::net::TcpConnection>(
        loop,
        "RpcChannelNoDelayConnection",
        accepted.Release(),
        te::net::InetAddress("127.0.0.1", 0, false),
        te::net::InetAddress("127.0.0.1", 0, false));
    Event established;
    loop->RunInLoop([&]() {
        connection->ConnectEstablished();
        established.Signal();
    });
    if (!Check(
            established.WaitFor(std::chrono::seconds{10}),
            "establish loopback connection")) {
        return false;
    }

    auto channel = RpcChannel::Create(connection, executor);

    int no_delay = 0;
    const bool enabled =
        GetSocketOption(accepted_fd, &no_delay) &&
        no_delay != 0;
    channel.reset();
    connection->ForceClose();
    (void)WaitUntil(
        [&]() { return connection->Disconnected(); },
        std::chrono::seconds{10});
    Event removed;
    loop->RunInLoop([&]() {
        connection->ConnectDestroyed();
        removed.Signal();
    });
    (void)removed.WaitFor(std::chrono::seconds{10});
    connection.reset();
    return Check(
        enabled,
        "RpcChannel did not enable TCP_NODELAY");
}

bool CheckHeartbeatPongWireFields() {
    std::array<int, 2> sockets{{-1, -1}};
    if (!Check(
            ::socketpair(
                AF_UNIX,
                SOCK_STREAM | SOCK_CLOEXEC,
                0,
                sockets.data()) == 0,
            "create heartbeat wire socket pair")) {
        return false;
    }
    Fd peer(sockets[0]);
    Fd local(sockets[1]);

    te::net::EventLoopThread loop_thread(
        nullptr,
        "RpcChannelHeartbeatWire");
    te::net::EventLoop* loop = loop_thread.StartLoop();
    te::rpc::EventLoopExecutor executor(loop);
    auto connection = std::make_shared<te::net::TcpConnection>(
        loop,
        "RpcChannelHeartbeatWireConnection",
        local.Release(),
        te::net::InetAddress("127.0.0.1", 0, false),
        te::net::InetAddress("127.0.0.1", 0, false));
    Event established;
    loop->RunInLoop([&]() {
        connection->ConnectEstablished();
        established.Signal();
    });
    const bool established_ok =
        established.WaitFor(std::chrono::seconds{10});

    auto channel = RpcChannel::Create(connection, executor);
    std::atomic<int> request_handler_calls{0};
    channel->SetRequestHandler(
        [&request_handler_calls](
            const RpcFrameHeader&, std::string_view) {
            request_handler_calls.fetch_add(
                1,
                std::memory_order_relaxed);
        });

    constexpr std::uint64_t kRequestId = 0x0102030405060708ULL;
    constexpr std::uint32_t kMethodId = 0x11223344U;
    constexpr std::string_view kPayload = "wire-probe";
    RpcFrameHeader request_header{};
    request_header.magic = te::rpc::kProtocolMagic;
    request_header.version = te::rpc::kProtocolVersion;
    request_header.flags = te::rpc::kFlagIsHeartbeat;
    request_header.status = 0;
    request_header.req_id = kRequestId;
    request_header.method_id = kMethodId;

    te::rpc::RpcCodec codec;
    te::net::Buffer incoming;
    const bool encoded =
        codec.Encode(request_header, kPayload, &incoming);
    const bool established_and_encoded =
        established_ok && encoded;
    if (established_and_encoded) {
        channel->OnMessage(connection, &incoming);
    }

    te::net::Buffer outgoing;
    const bool received =
        established_and_encoded &&
        ReadExact(
            peer.Get(),
            te::rpc::kFrameLengthPrefixSize +
                te::rpc::kFrameHeaderSize + kPayload.size(),
            &outgoing);
    RpcFrameHeader pong{};
    std::string pong_payload;
    bool decoded = false;
    const te::rpc::DecodeStatus decode_status =
        codec.Decode(
            &outgoing,
            [&](
                const RpcFrameHeader& header,
                std::string_view payload) {
                pong = header;
                pong_payload.assign(payload);
                decoded = true;
            });
    const bool pong_fields_match =
        received && decoded &&
        decode_status == te::rpc::DecodeStatus::kNeedMoreData &&
        pong.flags == static_cast<std::uint8_t>(
                          te::rpc::kFlagIsHeartbeat |
                          te::rpc::kFlagIsResponse) &&
        pong.req_id == kRequestId &&
        pong.method_id == kMethodId &&
        pong.status == 0 &&
        pong_payload == kPayload;

    channel.reset();
    peer.Close();
    connection->ForceClose();
    const bool disconnected = WaitUntil(
        [&]() { return connection->Disconnected(); },
        std::chrono::seconds{10});
    Event removed;
    loop->RunInLoop([&]() {
        connection->ConnectDestroyed();
        removed.Signal();
    });
    const bool destroyed =
        removed.WaitFor(std::chrono::seconds{10});
    connection.reset();

    return Check(
               pong_fields_match,
               "wire pong fields did not echo the heartbeat header") &&
           Check(
               disconnected && destroyed,
               "heartbeat wire connection did not close cleanly") &&
           Check(
               request_handler_calls.load(
                   std::memory_order_relaxed) == 0,
               "heartbeat pong invoked RequestHandler");
}

bool TestOutOfOrderConcurrentResponses() {
    TestDeadline deadline{"1000 out-of-order responses"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelOrderServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelOrderClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(fixture.Healthy(), "create loopback RPC connection")) {
        return false;
    }

    constexpr std::size_t kCallCount = 1000;
    auto server_channel = fixture.ServerChannel();
    auto client_channel = fixture.ClientChannel();
    if (!Check(
            server_channel && client_channel,
            "create RpcChannel endpoints")) {
        return false;
    }

    struct BufferedRequest {
        std::uint64_t req_id;
        std::uint32_t method_id;
        std::string payload;
    };
    std::vector<BufferedRequest> buffered;
    buffered.reserve(kCallCount);
    server_channel->SetRequestHandler(
        [&](
            const RpcFrameHeader& header,
            std::string_view payload) {
            BufferedRequest request{
                header.req_id,
                header.method_id,
                std::string(payload)};
            buffered.push_back(std::move(request));
            if (buffered.size() != kCallCount) {
                return;
            }

            std::vector<BufferedRequest> responses;
            responses.swap(buffered);
            for (auto it = responses.rbegin();
                 it != responses.rend();
                 ++it) {
                const std::string reply =
                    it->payload + ":reply";
                (void)server_channel->SendResponse(
                    it->req_id,
                    it->method_id,
                    RpcStatus::kOk,
                    reply);
            }
        });

    std::vector<te::coro::Task<RpcResult>> calls;
    calls.reserve(kCallCount);
    CallOptions options;
    options.timeout = std::chrono::seconds{15};
    for (std::size_t index = 0;
         index < kCallCount;
         ++index) {
        calls.emplace_back(
            client_channel->Call(
                17,
                "request-" + std::to_string(index),
                options));
    }

    const std::vector<RpcResult> results =
        te::coro::SyncWait(
            te::coro::WhenAll(std::move(calls)));
    bool all_ok =
        results.size() == kCallCount &&
        client_channel->PendingCount() == 0;
    for (std::size_t index = 0;
         index < results.size() && all_ok;
         ++index) {
        all_ok =
            results[index].status == RpcStatus::kOk &&
            results[index].payload ==
                "request-" + std::to_string(index) +
                    ":reply";
    }
    return Check(
               all_ok,
               "concurrent responses were not matched to callers") &&
           Check(
               client_channel->NextRequestId() ==
                   kCallCount + 1,
               "request IDs were not allocated monotonically");
}

bool TestHeartbeatFrontLineRouting() {
    TestDeadline deadline{"heartbeat front-line routing"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelHeartbeatServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelHeartbeatClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(fixture.Healthy(), "create heartbeat connection")) {
        return false;
    }

    auto server_channel = fixture.ServerChannel();
    auto client_channel = fixture.ClientChannel();
    if (!Check(
            server_channel && client_channel,
            "create heartbeat channels")) {
        return false;
    }

    std::atomic<int> unexpected_requests{0};
    const auto reject_request =
        [&unexpected_requests](
            const RpcFrameHeader&, std::string_view) {
            unexpected_requests.fetch_add(
                1,
                std::memory_order_relaxed);
        };
    server_channel->SetRequestHandler(reject_request);
    client_channel->SetRequestHandler(reject_request);

    const bool client_sent =
        client_channel->SendHeartbeat(101, "client-probe");
    const bool server_sent =
        server_channel->SendHeartbeat(202, "server-probe");
    if (!Check(
            client_sent && server_sent,
            "send heartbeat requests")) {
        return false;
    }

    const bool completed = WaitUntil(
        [&]() {
            return server_channel->HeartbeatPingCount() == 1 &&
                   server_channel->HeartbeatPongCount() == 1 &&
                   client_channel->HeartbeatPingCount() == 1 &&
                   client_channel->HeartbeatPongCount() == 1;
        },
        std::chrono::seconds{10});
    const bool wire_pong_ok =
        CheckHeartbeatPongWireFields();
    return Check(
               completed,
               "heartbeat request/response counters did not update") &&
           Check(
               unexpected_requests.load(
                   std::memory_order_relaxed) == 0,
               "heartbeat invoked RequestHandler") &&
           Check(
               client_channel->PendingCount() == 0 &&
                   server_channel->PendingCount() == 0,
               "heartbeat entered PendingCallTable") &&
           Check(
               wire_pong_ok,
               "heartbeat wire pong fields did not match");
}

bool TestInboundActivityAndBackpressureHysteresis() {
    TestDeadline deadline{"inbound activity and backpressure"};

    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelBackpressureServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelBackpressureClient");
    te::net::EventLoop* server_loop =
        server_thread.StartLoop();
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    const auto server_channel = fixture.ServerChannel();
    const auto client_channel = fixture.ClientChannel();
    const auto server_connection =
        fixture.ServerConnection();
    if (!Check(
            fixture.Healthy() &&
                server_channel &&
                client_channel &&
                server_connection,
            "create channels for backpressure test")) {
        return false;
    }

    const std::uint64_t initial_tick =
        server_channel->LastActiveTick();
    std::this_thread::sleep_for(
        std::chrono::milliseconds{20});
    const bool inbound_only =
        server_channel->LastActiveTick() == initial_tick &&
        server_channel->IdleDuration() >=
            std::chrono::milliseconds{10};

    const bool activity_sent =
        client_channel->SendHeartbeat(701, "activity");
    const bool activity_refreshed = WaitUntil(
        [&]() {
            return server_channel->LastActiveTick() !=
                   initial_tick;
        },
        std::chrono::seconds{10});

    server_channel->UpdateInflightBackpressure(4, 4, 2);
    const bool inflight_stopped = WaitUntil(
        [&]() {
            return server_channel->IsReadPaused() &&
                   server_channel->StopReadCount() == 1 &&
                   !server_connection->IsReading();
        },
        std::chrono::seconds{10});

    server_channel->OnOutputHighWaterMark(
        server_connection,
        64 * 1024);
    server_channel->UpdateInflightBackpressure(3, 4, 2);
    const bool output_kept_paused =
        server_channel->IsReadPaused() &&
        server_channel->StopReadCount() == 1 &&
        server_channel->StartReadCount() == 0;

    server_channel->UpdateInflightBackpressure(2, 4, 2);
    const bool one_reason_still_paused =
        server_channel->IsReadPaused() &&
        server_channel->StartReadCount() == 0;

    server_channel->OnOutputWriteComplete(
        server_connection);
    const bool both_clear_resumed = WaitUntil(
        [&]() {
            return !server_channel->IsReadPaused() &&
                   server_connection->IsReading() &&
                   server_channel->StartReadCount() == 1;
        },
        std::chrono::seconds{10});

    server_channel->OnOutputHighWaterMark(
        server_connection,
        64 * 1024);
    const bool output_stopped = WaitUntil(
        [&]() {
            return server_channel->IsReadPaused() &&
                   !server_connection->IsReading() &&
                   server_channel->StopReadCount() == 2;
        },
        std::chrono::seconds{10});
    server_channel->OnOutputWriteComplete(
        server_connection);
    const bool output_resumed = WaitUntil(
        [&]() {
            return !server_channel->IsReadPaused() &&
                   server_connection->IsReading() &&
                   server_channel->StartReadCount() == 2;
        },
        std::chrono::seconds{10});

    return Check(
               inbound_only,
               "idle time changed without inbound activity") &&
           Check(
               activity_sent && activity_refreshed,
               "inbound heartbeat did not refresh activity") &&
           Check(
               inflight_stopped,
               "in-flight high watermark did not stop reads") &&
           Check(
               output_kept_paused,
               "output high watermark disturbed in-flight reason") &&
           Check(
               one_reason_still_paused,
               "reads resumed before both pause reasons cleared") &&
           Check(
               both_clear_resumed,
               "reads did not resume after both reasons cleared") &&
           Check(
               output_stopped && output_resumed,
               "output callback hysteresis did not resume reads");
}

bool TestConcurrentInflightReconciliation() {
    TestDeadline deadline{"concurrent in-flight reconciliation"};

    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelConcurrentInflightServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelConcurrentInflightClient");
    te::net::EventLoop* server_loop =
        server_thread.StartLoop();
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    const auto channel = fixture.ServerChannel();
    const auto connection = fixture.ServerConnection();
    if (!Check(
            fixture.Healthy() && channel && connection,
            "create channels for concurrent in-flight test")) {
        return false;
    }

    constexpr std::size_t kWorkerCount = 4;
    constexpr std::size_t kHighWatermark = kWorkerCount;
    constexpr std::size_t kLowWatermark = 2;
    constexpr std::size_t kRounds = 100;
    std::barrier phase(kWorkerCount + 1);
    std::vector<std::thread> workers;
    workers.reserve(kWorkerCount);
    for (std::size_t worker = 0;
         worker < kWorkerCount;
         ++worker) {
        workers.emplace_back([&]() {
            for (std::size_t round = 0;
                 round < kRounds;
                 ++round) {
                (void)channel->IncrementInflight(
                    kHighWatermark,
                    kLowWatermark);
                phase.arrive_and_wait();
                phase.arrive_and_wait();
                (void)channel->DecrementInflight(
                    kHighWatermark,
                    kLowWatermark);
                phase.arrive_and_wait();
            }
        });
    }

    bool loop_updates_completed = true;
    for (std::size_t round = 0;
         round < kRounds;
         ++round) {
        phase.arrive_and_wait();
        Event completed;
        server_loop->RunInLoop(
            [channel, &completed]() {
                for (std::size_t count = 0;
                     count < kWorkerCount;
                     ++count) {
                    (void)channel->DecrementInflight(
                        kHighWatermark,
                        kLowWatermark);
                }
                for (std::size_t count = 0;
                     count < kWorkerCount;
                     ++count) {
                    (void)channel->IncrementInflight(
                        kHighWatermark,
                        kLowWatermark);
                }
                completed.Signal();
            });
        loop_updates_completed =
            completed.WaitFor(std::chrono::seconds{10}) &&
            loop_updates_completed;
        phase.arrive_and_wait();
        phase.arrive_and_wait();
    }
    for (auto& worker : workers) {
        worker.join();
    }

    const bool reconciled = WaitUntil(
        [&]() {
            return !channel->IsReadPaused() &&
                   connection->IsReading();
        },
        std::chrono::seconds{10});
    return Check(
               loop_updates_completed,
               "connection loop in-flight updates stalled") &&
           Check(
               reconciled,
               "quiescent channel remained paused");
}

bool TestOversizedPayloadRejected() {
    TestDeadline deadline{"oversized payload rejection"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelOversizedServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelOversizedClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(
            fixture.Healthy(),
            "create oversized-payload connection")) {
        return false;
    }

    auto client_channel = fixture.ClientChannel();
    if (!Check(
            client_channel != nullptr,
            "create oversized-payload channel")) {
        return false;
    }
    const std::uint64_t request_id =
        client_channel->NextRequestId();
    std::string payload(
        te::rpc::kMaxFrameSize -
            te::rpc::kFrameHeaderSize + 1,
        'x');
    const RpcResult result = te::coro::SyncWait(
        client_channel->Call(41, std::move(payload)));
    return Check(
               result.status == RpcStatus::kBadRequest,
               "oversized payload did not return BadRequest") &&
           Check(
               client_channel->PendingCount() == 0,
               "oversized payload entered PendingCallTable") &&
           Check(
               client_channel->NextRequestId() == request_id,
               "oversized payload consumed a request ID");
}

bool TestCallAfterClose() {
    TestDeadline deadline{"call after close"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelAfterCloseServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelAfterCloseClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(
            fixture.Healthy(),
            "create after-close connection")) {
        return false;
    }

    auto client_channel = fixture.ClientChannel();
    auto client_connection = fixture.ClientConnection();
    if (!Check(
            client_channel && client_connection,
            "create after-close endpoints")) {
        return false;
    }
    const std::uint64_t request_id =
        client_channel->NextRequestId();
    client_connection->ForceClose();
    const bool closed = WaitUntil(
        [&]() {
            return client_channel->IsClosed() &&
                   !client_channel->Connection();
        },
        std::chrono::seconds{10});
    if (!Check(closed, "connection did not close")) {
        return false;
    }

    const RpcResult result = te::coro::SyncWait(
        client_channel->Call(43, "after-close"));
    return Check(
               result.status == RpcStatus::kConnectionClosed,
               "Call after close did not return ConnectionClosed") &&
           Check(
               client_channel->PendingCount() == 0,
               "Call after close entered PendingCallTable") &&
           Check(
               client_channel->NextRequestId() == request_id,
               "Call after close consumed a request ID");
}

bool TestConcurrentConnectionAndClose() {
    TestDeadline deadline{"concurrent Connection and close"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelConnectionRaceServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelConnectionRaceClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(
            fixture.Healthy(),
            "create Connection-race connection")) {
        return false;
    }

    auto client_channel = fixture.ClientChannel();
    auto client_connection = fixture.ClientConnection();
    if (!Check(
            client_channel && client_connection,
            "create Connection-race endpoints")) {
        return false;
    }

    constexpr std::size_t kReaderCount = 8;
    std::atomic<bool> start{false};
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> ready{0};
    std::atomic<std::size_t> observed{0};
    std::atomic<bool> observed_empty{false};
    std::vector<std::thread> readers;
    readers.reserve(kReaderCount);
    for (std::size_t index = 0;
         index < kReaderCount;
         ++index) {
        readers.emplace_back(
            [&]() {
                ready.fetch_add(1, std::memory_order_release);
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                while (!stop.load(std::memory_order_acquire)) {
                    const auto connection =
                        client_channel->Connection();
                    if (!connection) {
                        observed_empty.store(
                            true,
                            std::memory_order_release);
                    } else {
                        observed.fetch_add(
                            1,
                            std::memory_order_relaxed);
                    }
                }
            });
    }
    const bool readers_ready = WaitUntil(
        [&]() {
            return ready.load(std::memory_order_acquire) ==
                   kReaderCount;
        },
        std::chrono::seconds{10});
    start.store(true, std::memory_order_release);
    const bool exercised = WaitUntil(
        [&]() {
            return observed.load(std::memory_order_relaxed) >=
                   1000;
        },
        std::chrono::seconds{10});
    client_connection->ForceClose();
    const bool closed = WaitUntil(
        [&]() {
            return client_channel->IsClosed() &&
                   !client_channel->Connection();
        },
        std::chrono::seconds{10});
    const bool observed_nil = WaitUntil(
        [&]() {
            return observed_empty.load(
                std::memory_order_acquire);
        },
        std::chrono::seconds{10});
    stop.store(true, std::memory_order_release);
    for (auto& reader : readers) {
        reader.join();
    }

    return Check(readers_ready, "Connection readers did not start") &&
           Check(exercised, "Connection readers did not run") &&
           Check(closed, "connection did not close during races") &&
           Check(
               observed_nil,
               "Connection did not return an empty snapshot after close");
}

struct BatchedCallOutcome {
    std::vector<RpcResult> results;
    bool unexpected_exception{false};
};

std::thread StartCallBatch(
    const std::shared_ptr<RpcChannel>& channel,
    std::size_t call_count,
    BatchedCallOutcome& outcome,
    Event& finished) {
    return std::thread(
        [channel, call_count, &outcome, &finished]() {
            std::vector<te::coro::Task<RpcResult>> calls;
            calls.reserve(call_count);
            CallOptions options;
            options.timeout = std::chrono::seconds{20};
            for (std::size_t index = 0;
                 index < call_count;
                 ++index) {
                calls.emplace_back(
                    channel->Call(
                        23,
                        "pending-" + std::to_string(index),
                        options));
            }
            try {
                outcome.results = te::coro::SyncWait(
                    te::coro::WhenAll(std::move(calls)));
            } catch (...) {
                outcome.unexpected_exception = true;
            }
            finished.Signal();
        });
}

bool TestDisconnectFastFailsPendingCalls() {
    TestDeadline deadline{"disconnect fast fail"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelDisconnectServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelDisconnectClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(fixture.Healthy(), "create disconnect connection")) {
        return false;
    }

    auto server_channel = fixture.ServerChannel();
    auto client_channel = fixture.ClientChannel();
    auto server_connection = fixture.ServerConnection();
    if (!Check(
            server_channel && client_channel && server_connection,
            "create disconnect endpoints")) {
        return false;
    }

    constexpr std::size_t kCallCount = 100;
    std::atomic<int> requests_received{0};
    server_channel->SetRequestHandler(
        [&requests_received](
            const RpcFrameHeader&, std::string_view) {
            requests_received.fetch_add(
                1,
                std::memory_order_release);
        });

    BatchedCallOutcome outcome;
    Event finished;
    std::thread driver = StartCallBatch(
        client_channel,
        kCallCount,
        outcome,
        finished);
    const bool ready = WaitUntil(
        [&]() {
            return client_channel->PendingCount() == kCallCount &&
                   requests_received.load(
                       std::memory_order_acquire) ==
                       static_cast<int>(kCallCount);
        },
        std::chrono::seconds{15});
    if (ready) {
        server_connection->ForceClose();
        server_connection.reset();
    }
    const bool completed =
        finished.WaitFor(std::chrono::seconds{20});
    driver.join();
    if (!Check(ready, "all calls did not reach pending state")) {
        return false;
    }

    bool all_fast_failed =
        completed && !outcome.unexpected_exception &&
        outcome.results.size() == kCallCount;
    for (const auto& result : outcome.results) {
        all_fast_failed =
            all_fast_failed &&
            result.status == RpcStatus::kConnectionClosed;
    }
    return Check(
               all_fast_failed,
               "disconnect did not fail every pending call") &&
           Check(
               client_channel->PendingCount() == 0,
               "disconnect left pending calls");
}

bool TestMalformedFrameForceClosesChannel() {
    TestDeadline deadline{"malformed frame force close"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelMalformedServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelMalformedClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(fixture.Healthy(), "create malformed-frame connection")) {
        return false;
    }

    auto server_channel = fixture.ServerChannel();
    auto client_channel = fixture.ClientChannel();
    auto server_connection = fixture.ServerConnection();
    auto client_connection = fixture.ClientConnection();
    if (!Check(
            server_channel && client_channel && server_connection &&
                client_connection,
            "create malformed-frame endpoints")) {
        return false;
    }

    constexpr std::size_t kCallCount = 25;
    std::atomic<int> requests_received{0};
    server_channel->SetRequestHandler(
        [&requests_received](
            const RpcFrameHeader&, std::string_view) {
            requests_received.fetch_add(
                1,
                std::memory_order_release);
        });

    BatchedCallOutcome outcome;
    Event finished;
    std::thread driver = StartCallBatch(
        client_channel,
        kCallCount,
        outcome,
        finished);
    const bool ready = WaitUntil(
        [&]() {
            return client_channel->PendingCount() == kCallCount &&
                   requests_received.load(
                       std::memory_order_acquire) ==
                       static_cast<int>(kCallCount);
        },
        std::chrono::seconds{15});
    if (ready) {
        te::net::Buffer frame;
        frame.AppendInt32(static_cast<int32_t>(
            te::rpc::kFrameHeaderSize));
        const std::array<std::uint8_t, te::rpc::kFrameHeaderSize>
            bad_header{};
        frame.Append(
            bad_header.data(),
            bad_header.size());
        server_connection->Send(&frame);
    }

    const bool completed =
        finished.WaitFor(std::chrono::seconds{20});
    driver.join();
    if (!Check(ready, "calls did not become pending before injection")) {
        return false;
    }

    bool all_protocol_errors =
        completed && !outcome.unexpected_exception &&
        outcome.results.size() == kCallCount;
    for (const auto& result : outcome.results) {
        all_protocol_errors =
            all_protocol_errors &&
            result.status == RpcStatus::kProtocolError;
    }
    return Check(
               all_protocol_errors,
               "malformed frame did not fail calls with protocol error") &&
           Check(
               client_channel->IsClosed(),
               "malformed frame did not close RpcChannel") &&
           Check(
               WaitUntil(
                   [&]() {
                       return client_connection->Disconnected();
                   },
                   std::chrono::seconds{10}),
               "malformed frame did not ForceClose TCP connection") &&
           Check(
               client_channel->PendingCount() == 0,
               "malformed frame left pending calls");
}

bool TestCallTimeout() {
    TestDeadline deadline{"call timeout"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelTimeoutServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelTimeoutClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(fixture.Healthy(), "create timeout connection")) {
        return false;
    }

    auto server_channel = fixture.ServerChannel();
    auto client_channel = fixture.ClientChannel();
    if (!Check(
            server_channel && client_channel,
            "create timeout channels")) {
        return false;
    }
    server_channel->SetRequestHandler(
        [](
            const RpcFrameHeader&, std::string_view) {});

    CallOptions options;
    options.timeout = std::chrono::milliseconds{75};
    const RpcResult result = te::coro::SyncWait(
        client_channel->Call(
            31,
            "timeout",
            options));
    return Check(
               result.status == RpcStatus::kTimeout,
               "Call did not return timeout status") &&
           Check(
               client_channel->PendingCount() == 0,
               "timeout left pending call");
}

bool TestCallCancellation() {
    TestDeadline deadline{"call cancellation"};
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcChannelCancelServer");
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcChannelCancelClient");
    te::net::EventLoop* server_loop = server_thread.StartLoop();
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor server_executor(server_loop);
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackFixture fixture(
        server_loop,
        client_loop,
        server_executor,
        client_executor);
    if (!Check(fixture.Healthy(), "create cancellation connection")) {
        return false;
    }

    auto server_channel = fixture.ServerChannel();
    auto client_channel = fixture.ClientChannel();
    if (!Check(
            server_channel && client_channel,
            "create cancellation channels")) {
        return false;
    }
    std::atomic<int> requests_received{0};
    server_channel->SetRequestHandler(
        [&requests_received](
            const RpcFrameHeader&, std::string_view) {
            requests_received.fetch_add(
                1,
                std::memory_order_release);
        });

    std::stop_source stop_source;
    CallOptions options;
    options.timeout = std::chrono::seconds{20};
    options.stop_token = stop_source.get_token();
    RpcResult result;
    bool unexpected_exception = false;
    Event finished;
    std::thread worker(
        [&]() {
            try {
                result = te::coro::SyncWait(
                    client_channel->Call(
                        37,
                        "cancel",
                        options));
            } catch (...) {
                unexpected_exception = true;
            }
            finished.Signal();
        });

    const bool ready = WaitUntil(
        [&]() {
            return client_channel->PendingCount() == 1 &&
                   requests_received.load(
                       std::memory_order_acquire) == 1;
        },
        std::chrono::seconds{10});
    if (ready) {
        (void)stop_source.request_stop();
    }
    const bool completed =
        finished.WaitFor(std::chrono::seconds{10});
    worker.join();
    return Check(
               ready,
               "cancel request did not become pending") &&
           Check(
               completed && !unexpected_exception,
               "cancelled call did not complete cleanly") &&
           Check(
               result.status == RpcStatus::kCancelled,
               "Call did not return cancelled status") &&
           Check(
               client_channel->PendingCount() == 0,
               "cancellation left pending call");
}

}  // namespace

int main() {
    const std::array<
        std::pair<const char*, bool (*)()>,
        12>
        tests{{
            {"default TCP_NODELAY", TestDefaultTcpNoDelay},
            {"1000 out-of-order responses",
             TestOutOfOrderConcurrentResponses},
            {"heartbeat front-line routing",
             TestHeartbeatFrontLineRouting},
            {"inbound activity and backpressure hysteresis",
             TestInboundActivityAndBackpressureHysteresis},
            {"concurrent in-flight reconciliation",
             TestConcurrentInflightReconciliation},
            {"oversized payload rejection",
             TestOversizedPayloadRejected},
            {"call after close", TestCallAfterClose},
            {"concurrent Connection and close",
             TestConcurrentConnectionAndClose},
            {"disconnect fast fail",
             TestDisconnectFastFailsPendingCalls},
            {"malformed frame force close",
             TestMalformedFrameForceClosesChannel},
            {"call timeout", TestCallTimeout},
            {"call cancellation", TestCallCancellation},
        }};

    bool passed = true;
    for (const auto& [name, test] : tests) {
        if (!test()) {
            std::fprintf(
                stderr,
                "rpc_channel_test case failed: %s\n",
                name);
            passed = false;
        }
    }
    return passed ? 0 : 1;
}
