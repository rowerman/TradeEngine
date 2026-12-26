#include "te/rpc/rpc_server.h"

#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_client.h"
#include "te/net/tcp_connection.h"
#include "te/rpc/codec.h"
#include "te/rpc/event_loop_executor.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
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
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using te::rpc::CallOptions;
using te::rpc::MethodHandler;
using te::rpc::RpcChannel;
using te::rpc::RpcResult;
using te::rpc::RpcServer;
using te::rpc::RpcServerOptions;
using te::rpc::RpcStatus;

constexpr std::uint32_t kEchoMethod = 1;
constexpr std::uint32_t kRuntimeErrorMethod = 2;
constexpr std::uint32_t kUnknownExceptionMethod = 3;
constexpr std::uint32_t kAsyncRuntimeErrorMethod = 4;
constexpr std::uint32_t kSlowOffloadMethod = 5;
constexpr std::uint32_t kFastInlineMethod = 6;
constexpr std::uint32_t kOffloadRuntimeErrorMethod = 7;
constexpr std::uint32_t kOffloadUnknownExceptionMethod = 8;
constexpr std::uint32_t kExternalPoolMethod = 9;
constexpr std::uint32_t kLoopStopOffloadMethod = 10;
constexpr std::uint32_t kStoppedPoolMethod = 11;
constexpr std::uint32_t kStopSlowMethod = 12;
constexpr std::uint32_t kStopThrowMethod = 13;
constexpr std::uint32_t kLargeResponseMethod = 14;
constexpr std::uint32_t kUnknownMethod = 0xFFFFU;

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr,
            "rpc_server_test failed: %s\n",
            message);
        return false;
    }
    return true;
}

class TestDeadline {
public:
    explicit TestDeadline(const char* name)
        : thread_([this, name]() {
              std::unique_lock lock(mu_);
              if (!cv_.wait_for(
                      lock,
                      std::chrono::seconds{90},
                      [this]() { return finished_; })) {
                  std::fprintf(
                      stderr,
                      "rpc_server_test timed out: %s\n",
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

template <typename Predicate>
bool WaitUntil(
    Predicate&& predicate,
    std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (!predicate()) {
        if (Clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds{1});
    }
    return true;
}

class Fd {
public:
    explicit Fd(int value) noexcept : value_(value) {}

    ~Fd() {
        Close();
    }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;

    Fd(Fd&& other) noexcept : value_(other.value_) {
        other.value_ = -1;
    }

    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            Close();
            value_ = other.value_;
            other.value_ = -1;
        }
        return *this;
    }

    void Close() noexcept {
        if (value_ >= 0) {
            ::close(value_);
            value_ = -1;
        }
    }

    [[nodiscard]] int Get() const noexcept {
        return value_;
    }

private:
    int value_;
};

Fd ConnectLoopback(std::uint16_t port) {
    Fd socket_fd(
        ::socket(
            AF_INET,
            SOCK_STREAM | SOCK_CLOEXEC,
            0));
    if (socket_fd.Get() < 0) {
        return socket_fd;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(
            AF_INET,
            "127.0.0.1",
            &address.sin_addr) != 1) {
        socket_fd.Close();
        return socket_fd;
    }

    int result = 0;
    do {
        result = ::connect(
            socket_fd.Get(),
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address));
    } while (result < 0 && errno == EINTR);
    if (result != 0) {
        socket_fd.Close();
    }
    return socket_fd;
}

bool SendAll(int fd, std::string_view bytes) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const ssize_t count = ::send(
            fd,
            bytes.data() + sent,
            bytes.size() - sent,
            MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(count);
    }
    return true;
}

bool ReceiveSome(
    int fd,
    int timeout_ms,
    char* data,
    std::size_t capacity,
    ssize_t* received) {
    pollfd descriptor{fd, POLLIN, 0};
    int ready = 0;
    do {
        ready = ::poll(&descriptor, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0 ||
        (descriptor.revents &
         (POLLIN | POLLHUP | POLLERR)) == 0) {
        return false;
    }

    do {
        *received =
            ::recv(fd, data, capacity, 0);
    } while (*received < 0 && errno == EINTR);
    return true;
}

std::string EncodeRequest(
    std::uint64_t req_id,
    std::uint32_t method_id,
    std::string_view payload = {}) {
    te::rpc::RpcFrameHeader header{};
    header.magic = te::rpc::kProtocolMagic;
    header.version = te::rpc::kProtocolVersion;
    header.req_id = req_id;
    header.method_id = method_id;

    te::net::Buffer buffer;
    te::rpc::RpcCodec codec;
    if (!codec.Encode(header, payload, &buffer)) {
        return {};
    }
    return std::string(
        buffer.Peek(),
        buffer.ReadableBytes());
}

class ServerFixture {
public:
    explicit ServerFixture(
        RpcServerOptions options = {},
        std::function<void(RpcServer&)> configure = {})
        : thread_(nullptr, "RpcServerTest"),
          loop_(thread_.StartLoop()),
          server_(std::make_unique<RpcServer>(
              loop_,
              te::net::InetAddress(0, true, false),
              std::move(options))) {
        if (configure) {
            configure(*server_);
        }
        int saved_errno = 0;
        healthy_ = server_->Start(&saved_errno);
        if (healthy_) {
            port_ = server_->LocalAddress().Port();
        }
    }

    ~ServerFixture() {
        server_->Stop();
    }

    [[nodiscard]] bool Healthy() const noexcept {
        return healthy_;
    }

    [[nodiscard]] std::uint16_t Port() const noexcept {
        return port_;
    }

    [[nodiscard]] RpcServer& Server() noexcept {
        return *server_;
    }

    [[nodiscard]] te::net::EventLoop* BaseLoop() noexcept {
        return loop_;
    }

private:
    te::net::EventLoopThread thread_;
    te::net::EventLoop* loop_;
    std::unique_ptr<RpcServer> server_;
    bool healthy_{false};
    std::uint16_t port_{0};
};

struct ClientState {
    std::mutex mu;
    std::shared_ptr<RpcChannel> channel;
};

class LoopbackClient {
public:
    LoopbackClient(
        te::net::EventLoop* loop,
        te::rpc::EventLoopExecutor& executor,
        std::uint16_t port,
        std::string name)
        : state_(std::make_shared<ClientState>()),
          client_(std::make_unique<te::net::TcpClient>(
              loop,
              te::net::InetAddress("127.0.0.1", port, false),
              std::move(name))) {
        client_->SetConnectionCallback(
            [state = state_, &executor](
                const te::net::TcpConnectionPtr& conn) {
                if (conn->Connected()) {
                    auto channel = RpcChannel::Create(
                        conn,
                        executor);
                    const std::lock_guard lock(state->mu);
                    state->channel = std::move(channel);
                    return;
                }

                std::shared_ptr<RpcChannel> channel;
                {
                    const std::lock_guard lock(state->mu);
                    channel = std::move(state->channel);
                }
                if (channel) {
                    channel->OnClose(conn);
                }
            });
        client_->SetMessageCallback(
            [state = state_](
                const te::net::TcpConnectionPtr& conn,
                te::net::Buffer* buffer,
                te::net::Timestamp) {
                std::shared_ptr<RpcChannel> channel;
                {
                    const std::lock_guard lock(state->mu);
                    channel = state->channel;
                }
                if (channel) {
                    channel->OnMessage(conn, buffer);
                }
            });
        client_->Connect();
        connected_ = WaitUntil(
            [this]() {
                const std::lock_guard lock(state_->mu);
                return state_->channel != nullptr &&
                       state_->channel->Connection() != nullptr;
            },
            std::chrono::seconds{10});
    }

    ~LoopbackClient() {
        Close();
    }

    LoopbackClient(const LoopbackClient&) = delete;
    LoopbackClient& operator=(const LoopbackClient&) = delete;

    [[nodiscard]] bool Connected() const noexcept {
        return connected_;
    }

    [[nodiscard]] std::shared_ptr<RpcChannel> Channel() const {
        const std::lock_guard lock(state_->mu);
        return state_->channel;
    }

    void Close() noexcept {
        if (!client_) {
            return;
        }

        auto channel = Channel();
        if (channel) {
            if (const auto connection = channel->Connection()) {
                connection->ForceClose();
            }
        }
        (void)WaitUntil(
            [this]() { return Channel() == nullptr; },
            std::chrono::seconds{10});
        client_.reset();
    }

private:
    std::shared_ptr<ClientState> state_;
    std::unique_ptr<te::net::TcpClient> client_;
    bool connected_{false};
};

MethodHandler EchoHandler() {
    return [](std::string payload)
        -> te::coro::Task<RpcResult> {
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
}

MethodHandler RuntimeErrorHandler() {
    return [](std::string) -> te::coro::Task<RpcResult> {
        throw std::runtime_error("expected runtime error");
    };
}

MethodHandler UnknownExceptionHandler() {
    return [](std::string) -> te::coro::Task<RpcResult> {
        throw 42;
        co_return RpcResult{};
    };
}

MethodHandler AsyncRuntimeErrorHandler(
    te::rpc::EventLoopExecutor& executor) {
    return [&executor](
               std::string) -> te::coro::Task<RpcResult> {
        co_await te::rpc::AsyncSleep(
            executor,
            std::chrono::milliseconds{5});
        throw std::runtime_error("expected async runtime error");
    };
}

bool TestHeartbeatReapsSilentPeer() {
    TestDeadline deadline{"idle connection reaping"};
    RpcServerOptions options;
    options.heartbeat_interval = std::chrono::milliseconds{30};
    options.idle_timeout = std::chrono::milliseconds{100};
    ServerFixture fixture(options);
    if (!Check(fixture.Healthy(), "start idle-reaper server")) {
        return false;
    }

    Fd peer = ConnectLoopback(fixture.Port());
    if (!Check(
            peer.Get() >= 0,
            "connect silent heartbeat peer")) {
        return false;
    }
    if (!Check(
            WaitUntil(
                [&]() {
                    return fixture.Server()
                               .ActiveConnectionCount() == 1;
                },
                std::chrono::seconds{10}),
            "server did not accept silent peer")) {
        return false;
    }

    const auto started = Clock::now();
    std::array<char, 4096> buffer{};
    ssize_t received = 0;
    const bool ping_observed = ReceiveSome(
        peer.Get(),
        500,
        buffer.data(),
        buffer.size(),
        &received);
    const ssize_t ping_bytes = received;
    const bool idle_closed = WaitUntil(
        [&]() {
            return fixture.Server().IdleClosedCount() >= 1 &&
                   fixture.Server()
                           .ActiveConnectionCount() == 0;
        },
        std::chrono::seconds{1});

    bool disconnected = false;
    while (Clock::now() - started < std::chrono::seconds{1}) {
        if (!ReceiveSome(
                peer.Get(),
                50,
                buffer.data(),
                buffer.size(),
                &received)) {
            continue;
        }
        if (received <= 0) {
            disconnected = true;
            break;
        }
    }

    return Check(
               ping_observed && ping_bytes > 0,
               "server did not send a heartbeat to silent peer") &&
           Check(
               idle_closed,
               "idle reaper did not close silent peer") &&
           Check(
               disconnected,
               "silent peer did not observe disconnect") &&
           Check(
               Clock::now() - started < std::chrono::seconds{1},
               "idle peer disconnect was not prompt");
}

bool TestHeartbeatKeepsResponsivePeerAlive() {
    TestDeadline deadline{"healthy heartbeat peer"};
    RpcServerOptions options;
    options.heartbeat_interval = std::chrono::milliseconds{25};
    options.idle_timeout = std::chrono::milliseconds{120};
    bool registered = false;
    ServerFixture fixture(
        options,
        [&registered](RpcServer& server) {
            registered = server.RegisterMethod(
                kEchoMethod,
                EchoHandler());
        });
    if (!Check(
            registered && fixture.Healthy(),
            "start heartbeat server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerHeartbeatClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerHeartbeatConnection");
    if (!Check(
            client.Connected(),
            "connect healthy heartbeat peer")) {
        return false;
    }

    std::this_thread::sleep_for(
        std::chrono::milliseconds{350});
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{10};
    const RpcResult result = te::coro::SyncWait(
        client.Channel()->Call(
            kEchoMethod,
            "alive",
            call_options));

    return Check(
               fixture.Server().ActiveConnectionCount() == 1,
               "heartbeat response did not keep connection active") &&
           Check(
               fixture.Server().IdleClosedCount() == 0,
               "idle reaper closed responsive peer") &&
           Check(
               result.status == RpcStatus::kOk &&
                   result.payload == "alive",
               "connection kept alive by heartbeat stopped serving RPC");
}

bool TestInflightBackpressureHysteresis() {
    TestDeadline deadline{"in-flight backpressure hysteresis"};
    RpcServerOptions options;
    options.worker_threads = 5;
    options.max_inflight_per_connection = 4;
    options.inflight_resume_watermark = 2;

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    std::size_t permits = 0;
    std::atomic<std::size_t> started{0};
    bool registered = false;
    ServerFixture fixture(
        options,
        [&] (RpcServer& server) {
            registered = server.RegisterMethod(
                kEchoMethod,
                [&gate_mu,
                 &gate_cv,
                 &permits,
                 &started](std::string payload)
                    -> te::coro::Task<RpcResult> {
                    started.fetch_add(
                        1,
                        std::memory_order_release);
                    std::unique_lock lock(gate_mu);
                    gate_cv.wait(
                        lock,
                        [&permits]() {
                            return permits > 0;
                        });
                    --permits;
                    co_return RpcResult{
                        RpcStatus::kOk,
                        std::move(payload)};
                },
                te::rpc::MethodOptions{
                    .offload_to_worker = true});
        });
    if (!Check(
            registered && fixture.Healthy(),
            "start in-flight backpressure server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerInflightClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerInflightConnection");
    if (!Check(client.Connected(), "connect in-flight client")) {
        return false;
    }

    const auto channel = client.Channel();
    std::atomic<std::size_t> completed{0};
    std::atomic<std::size_t> failures{0};
    const auto call = [&channel, &completed, &failures]() {
        CallOptions call_options;
        call_options.timeout = std::chrono::seconds{20};
        try {
            const RpcResult result = te::coro::SyncWait(
                channel->Call(
                    kEchoMethod,
                    "gated",
                    call_options));
            if (result.status != RpcStatus::kOk ||
                result.payload != "gated") {
                failures.fetch_add(
                    1,
                    std::memory_order_relaxed);
            }
        } catch (...) {
            failures.fetch_add(
                1,
                std::memory_order_relaxed);
        }
        completed.fetch_add(
            1,
            std::memory_order_release);
    };
    const auto release_one = [&gate_mu, &gate_cv, &permits]() {
        {
            const std::lock_guard lock(gate_mu);
            ++permits;
        }
        gate_cv.notify_one();
    };

    std::vector<std::thread> callers;
    callers.reserve(5);
    for (std::size_t index = 0; index < 4; ++index) {
        callers.emplace_back(call);
    }
    const bool high_watermark_reached = WaitUntil(
        [&]() {
            return started.load(std::memory_order_acquire) == 4 &&
                   fixture.Server().ActiveTaskCount() == 4;
        },
        std::chrono::seconds{10});

    callers.emplace_back(call);
    std::this_thread::sleep_for(
        std::chrono::milliseconds{100});
    const bool fifth_held_at_high_watermark =
        started.load(std::memory_order_acquire) == 4;

    release_one();
    const bool first_released = WaitUntil(
        [&]() {
            return completed.load(std::memory_order_acquire) == 1 &&
                   fixture.Server().ActiveTaskCount() == 3;
        },
        std::chrono::seconds{10});
    std::this_thread::sleep_for(
        std::chrono::milliseconds{50});
    const bool still_held_at_three =
        started.load(std::memory_order_acquire) == 4;

    release_one();
    const bool resumed_at_low_watermark = WaitUntil(
        [&]() {
            return started.load(std::memory_order_acquire) >= 5;
        },
        std::chrono::seconds{10});

    {
        const std::lock_guard lock(gate_mu);
        permits += 16;
    }
    gate_cv.notify_all();
    for (auto& caller : callers) {
        caller.join();
    }
    const bool drained = WaitUntil(
        [&]() {
            return fixture.Server().ActiveTaskCount() == 0;
        },
        std::chrono::seconds{10});

    return Check(
               high_watermark_reached,
               "four in-flight requests did not reach high watermark") &&
           Check(
               fifth_held_at_high_watermark,
               "fifth request was read while backpressured") &&
           Check(
               first_released,
               "first response did not leave three requests active") &&
           Check(
               still_held_at_three,
               "reads resumed above the low watermark") &&
           Check(
               resumed_at_low_watermark,
               "reads did not resume at the low watermark") &&
           Check(
               completed.load(std::memory_order_acquire) == 5 &&
                   failures.load(std::memory_order_relaxed) == 0,
               "gated calls returned unexpected results") &&
           Check(drained, "gated calls did not drain");
}

bool TestOutputHighWaterMarkBackpressure() {
    TestDeadline deadline{"output high-water-mark backpressure"};
    constexpr std::size_t kInitialRequests = 64;
    constexpr std::size_t kMarkerRequests = 16;
    constexpr std::size_t kResponseSize = 256 * 1024;

    RpcServerOptions options;
    options.output_high_water_mark = 64 * 1024;
    std::atomic<std::size_t> large_started{0};
    std::atomic<std::size_t> marker_started{0};
    bool registered = false;
    ServerFixture fixture(
        options,
        [&] (RpcServer& server) {
            const std::string response(
                kResponseSize,
                'x');
            registered =
                server.RegisterMethod(
                    kLargeResponseMethod,
                    [&large_started, response](
                        std::string)
                        -> te::coro::Task<RpcResult> {
                        large_started.fetch_add(
                            1,
                            std::memory_order_release);
                        co_return RpcResult{
                            RpcStatus::kOk,
                            response};
                    }) &&
                server.RegisterMethod(
                    kEchoMethod,
                    [&marker_started](
                        std::string payload)
                        -> te::coro::Task<RpcResult> {
                        marker_started.fetch_add(
                            1,
                            std::memory_order_release);
                        co_return RpcResult{
                            RpcStatus::kOk,
                            std::move(payload)};
                    });
        });
    if (!Check(
            registered && fixture.Healthy(),
            "start output-backpressure server")) {
        return false;
    }

    Fd peer = ConnectLoopback(fixture.Port());
    if (!Check(
            peer.Get() >= 0 &&
                WaitUntil(
                    [&]() {
                        return fixture.Server()
                                   .ActiveConnectionCount() == 1;
                    },
                    std::chrono::seconds{10}),
            "connect slow-reading client")) {
        return false;
    }

    std::string requests;
    for (std::size_t index = 0;
         index < kInitialRequests;
         ++index) {
        requests += EncodeRequest(
            index + 1,
            kLargeResponseMethod);
    }
    const bool initial_sent = SendAll(peer.Get(), requests);
    const bool initial_dispatched =
        initial_sent &&
        WaitUntil(
            [&]() {
                return large_started.load(
                           std::memory_order_acquire) > 0 &&
                       fixture.Server().ActiveTaskCount() == 0;
            },
            std::chrono::seconds{15});

    std::this_thread::sleep_for(
        std::chrono::milliseconds{100});
    requests.clear();
    for (std::size_t index = 0;
         index < kMarkerRequests;
         ++index) {
        requests += EncodeRequest(
            1000 + index,
            kEchoMethod,
            "marker");
    }
    const bool marker_sent = SendAll(peer.Get(), requests);
    std::this_thread::sleep_for(
        std::chrono::milliseconds{150});
    const bool output_pause_held_markers =
        marker_started.load(std::memory_order_acquire) == 0;

    std::array<char, 256 * 1024> receive_buffer{};
    const auto drain_deadline =
        Clock::now() + std::chrono::seconds{20};
    bool draining = true;
    while (draining &&
           marker_started.load(std::memory_order_acquire) == 0 &&
           Clock::now() < drain_deadline) {
        ssize_t received = 0;
        if (!ReceiveSome(
                peer.Get(),
                100,
                receive_buffer.data(),
                receive_buffer.size(),
                &received)) {
            continue;
        }
        if (received <= 0) {
            draining = false;
        }
    }
    const bool resumed_after_drain =
        draining &&
        WaitUntil(
            [&]() {
                return marker_started.load(
                           std::memory_order_acquire) > 0 &&
                       fixture.Server().ActiveTaskCount() == 0;
            },
            std::chrono::seconds{10});

    return Check(
               initial_sent && initial_dispatched,
               "large responses were not dispatched") &&
           Check(
               marker_sent,
               "send marker requests") &&
           Check(
               output_pause_held_markers,
               "output high watermark did not stop reads") &&
           Check(
               resumed_after_drain,
               "write completion did not resume reads");
}

bool TestRegistrationAndLifecycle() {
    TestDeadline deadline{"registration and lifecycle"};

    te::net::EventLoop loop;
    const te::net::InetAddress address(0, true, false);
    bool null_loop_rejected = false;
    try {
        RpcServer invalid(nullptr, address);
        (void)invalid;
    } catch (const std::invalid_argument&) {
        null_loop_rejected = true;
    }

    RpcServerOptions too_small_options;
    too_small_options.max_frame_size =
        te::rpc::kFrameHeaderSize - 1;
    bool small_frame_rejected = false;
    try {
        RpcServer invalid(&loop, address, too_small_options);
        (void)invalid;
    } catch (const std::invalid_argument&) {
        small_frame_rejected = true;
    }

    RpcServerOptions too_large_options;
    too_large_options.max_frame_size =
        te::rpc::kMaxFrameSize + 1;
    bool large_frame_rejected = false;
    try {
        RpcServer invalid(&loop, address, too_large_options);
        (void)invalid;
    } catch (const std::invalid_argument&) {
        large_frame_rejected = true;
    }

    bool stack_server_clean = false;
    {
        RpcServer server(&loop, address);
        stack_server_clean =
            Check(
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()),
                "register method before Start") &&
            Check(
                !server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()),
                "duplicate method registration was accepted") &&
            Check(
                !server.RegisterMethod(
                    kRuntimeErrorMethod,
                    MethodHandler{}),
                "null handler was accepted") &&
            Check(
                server.RegisteredMethodCount() == 1,
                "registered method count changed for rejected handlers");
    }

    te::net::EventLoopThread thread(
        nullptr,
        "RpcServerRegistration");
    RpcServer server(
        thread.StartLoop(),
        address);
    const bool registered =
        server.RegisterMethod(
            kEchoMethod,
            EchoHandler());
    int saved_errno = -1;
    const bool started = server.Start(&saved_errno);
    int idempotent_errno = EADDRINUSE;
    const bool started_again =
        server.Start(&idempotent_errno);
    const bool rejected_after_start =
        !server.RegisterMethod(
            kRuntimeErrorMethod,
            RuntimeErrorHandler());
    const bool started_before_stop = server.IsStarted();
    server.Stop();

    return Check(
               null_loop_rejected,
               "null EventLoop was not rejected") &&
           Check(
               small_frame_rejected,
               "undersized max_frame_size was not rejected") &&
           Check(
               large_frame_rejected,
               "oversized max_frame_size was not rejected") &&
           stack_server_clean &&
           Check(registered, "register method before Start failed") &&
           Check(started, "initial Start failed") &&
           Check(saved_errno == 0, "successful Start did not clear errno") &&
           Check(started_again, "idempotent Start failed") &&
           Check(
               idempotent_errno == 0,
               "idempotent Start did not clear errno") &&
           Check(
               started_before_stop,
               "server did not report its started state") &&
           Check(
               server.RegisteredMethodCount() == 1,
               "registration after Start changed method count") &&
           Check(
               rejected_after_start,
               "registration after Start succeeded") &&
           Check(
               !server.IsStarted(),
               "Stop did not clear started state");
}

bool TestRejectsInvalidInflightResumeWatermark() {
    te::net::EventLoopThread thread(
        nullptr,
        "RpcServerInvalidInflightWatermark");
    te::net::EventLoop* loop = thread.StartLoop();
    const auto rejects = [loop](std::size_t resume_watermark) {
        RpcServerOptions options;
        options.max_inflight_per_connection = 4;
        options.inflight_resume_watermark = resume_watermark;
        try {
            RpcServer server(
                loop,
                te::net::InetAddress(0, true, false),
                options);
        } catch (const std::invalid_argument& error) {
            return std::string_view(error.what()) ==
                "RpcServer inflight_resume_watermark must be less "
                "than max_inflight_per_connection";
        }
        return false;
    };
    return Check(
               rejects(4),
               "resume watermark equal to high watermark was accepted") &&
           Check(
               rejects(5),
               "resume watermark above high watermark was accepted");
}

bool TestStartFailureCanRetry() {
    TestDeadline deadline{"non-fatal Start failure"};

    Fd listener(
        ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!Check(listener.Get() >= 0, "create occupied socket")) {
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
            "configure occupied socket")) {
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
            "bind occupied socket") ||
        !Check(
            ::listen(listener.Get(), 1) == 0,
            "listen on occupied socket")) {
        return false;
    }

    socklen_t length = sizeof(address);
    if (!Check(
            ::getsockname(
                listener.Get(),
                reinterpret_cast<sockaddr*>(&address),
                &length) == 0,
            "discover occupied port")) {
        return false;
    }

    te::net::EventLoopThread thread(
        nullptr,
        "RpcServerStartFailure");
    RpcServer server(
        thread.StartLoop(),
        te::net::InetAddress(
            "127.0.0.1",
            ntohs(address.sin_port),
            false));
    if (!Check(
            server.RegisterMethod(
                kEchoMethod,
                EchoHandler()),
            "register method before failed Start")) {
        return false;
    }

    int saved_errno = 0;
    const bool failed = !server.Start(&saved_errno);
    const bool unstarted = !server.IsStarted();
    const bool retry_registration =
        server.RegisterMethod(
            kRuntimeErrorMethod,
            RuntimeErrorHandler());

    listener.Close();
    const bool retried = server.Start();
    bool retry_method_served = false;
    if (retried) {
        te::net::EventLoopThread client_thread(
            nullptr,
            "RpcServerStartFailureClient");
        te::net::EventLoop* client_loop =
            client_thread.StartLoop();
        te::rpc::EventLoopExecutor client_executor(client_loop);
        {
            LoopbackClient client(
                client_loop,
                client_executor,
                server.LocalAddress().Port(),
                "RpcServerStartFailureConnection");
            if (client.Connected()) {
                CallOptions options;
                options.timeout = std::chrono::seconds{10};
                const RpcResult result =
                    te::coro::SyncWait(
                        client.Channel()->Call(
                            kRuntimeErrorMethod,
                            "registered after failed Start",
                            options));
                retry_method_served =
                    result.status == RpcStatus::kInternalError;
            }
        }
        client_executor.Invalidate();
    }
    server.Stop();

    return Check(failed, "occupied port did not fail Start") &&
           Check(
               saved_errno == EADDRINUSE,
               "failed Start did not preserve EADDRINUSE") &&
           Check(
               unstarted,
               "failed Start marked server as started") &&
           Check(
               retry_registration,
               "registration was not re-enabled after failed Start") &&
           Check(
               retried,
               "Start was not retryable after bind failure") &&
           Check(
               retry_method_served,
               "rebuilt registry did not serve method registered after failure");
}

bool TestUnknownMethodAndExceptionIsolation() {
    TestDeadline deadline{"unknown method and exception isolation"};
    bool configured = true;
    ServerFixture fixture(
        {},
        [&configured](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()) &&
                server.RegisterMethod(
                    kRuntimeErrorMethod,
                    RuntimeErrorHandler()) &&
                server.RegisterMethod(
                    kUnknownExceptionMethod,
                    UnknownExceptionHandler());
        });
    if (!Check(configured, "register initial methods") ||
        !Check(fixture.Healthy(), "start RpcServer")) {
        return false;
    }

    RpcServer& server = fixture.Server();

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerExceptionClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerExceptionClientConnection");
    if (!Check(client.Connected(), "connect RPC client")) {
        return false;
    }

    CallOptions options;
    options.timeout = std::chrono::seconds{10};
    const auto channel = client.Channel();
    const RpcResult unknown = te::coro::SyncWait(
        channel->Call(kUnknownMethod, "missing", options));
    const RpcResult runtime_error = te::coro::SyncWait(
        channel->Call(kRuntimeErrorMethod, "runtime", options));
    const RpcResult unknown_exception = te::coro::SyncWait(
        channel->Call(kUnknownExceptionMethod, "unknown", options));
    const RpcResult healthy = te::coro::SyncWait(
        channel->Call(kEchoMethod, "still healthy", options));
    const bool tasks_drained = WaitUntil(
        [&server]() { return server.ActiveTaskCount() == 0; },
        std::chrono::seconds{10});

    client.Close();
    client_executor.Invalidate();

    return Check(
               unknown.status == RpcStatus::kMethodNotFound,
               "unknown method did not return MethodNotFound") &&
           Check(
               runtime_error.status == RpcStatus::kInternalError,
               "std exception did not return InternalError") &&
           Check(
               unknown_exception.status == RpcStatus::kInternalError,
               "non-std exception did not return InternalError") &&
           Check(
               healthy.status == RpcStatus::kOk &&
                   healthy.payload == "still healthy",
               "server did not remain healthy after exceptions") &&
           Check(
               tasks_drained,
               "dispatched tasks did not drain");
}

bool TestAsyncExceptionIsolation() {
    TestDeadline deadline{"async exception isolation"};

    te::net::EventLoopThread async_thread(
        nullptr,
        "RpcServerAsyncException");
    te::rpc::EventLoopExecutor async_executor(
        async_thread.StartLoop());
    bool configured = true;
    ServerFixture fixture(
        {},
        [&configured, &async_executor](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()) &&
                server.RegisterMethod(
                    kAsyncRuntimeErrorMethod,
                    AsyncRuntimeErrorHandler(async_executor));
        });
    if (!Check(configured, "register async exception methods") ||
        !Check(fixture.Healthy(), "start async exception server")) {
        async_executor.Invalidate();
        return false;
    }

    RpcServer& server = fixture.Server();
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerAsyncExceptionClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerAsyncExceptionConnection");

    RpcResult async_error{
        RpcStatus::kConnectionClosed,
        {}};
    RpcResult healthy{
        RpcStatus::kConnectionClosed,
        {}};
    if (client.Connected()) {
        CallOptions options;
        options.timeout = std::chrono::seconds{10};
        async_error = te::coro::SyncWait(
            client.Channel()->Call(
                kAsyncRuntimeErrorMethod,
                "async runtime",
                options));
        healthy = te::coro::SyncWait(
            client.Channel()->Call(
                kEchoMethod,
                "still healthy",
                options));
    }
    const bool tasks_drained = WaitUntil(
        [&server]() { return server.ActiveTaskCount() == 0; },
        std::chrono::seconds{10});

    client.Close();
    client_executor.Invalidate();
    async_executor.Invalidate();

    return Check(client.Connected(), "connect async RPC client") &&
           Check(
               async_error.status == RpcStatus::kInternalError,
               "async std exception did not return InternalError") &&
           Check(
               healthy.status == RpcStatus::kOk &&
                   healthy.payload == "still healthy",
               "server did not remain healthy after async exception") &&
           Check(
               tasks_drained,
               "async exception task did not drain");
}

bool TestOffloadedSlowRpcDoesNotBlockSameLoop() {
    TestDeadline deadline{"offloaded slow RPC isolation"};
    RpcServerOptions options;
    options.io_threads = 0;
    options.worker_threads = 2;

    std::mutex state_mu;
    std::condition_variable state_cv;
    bool slow_started = false;
    bool io_thread_consistent = true;
    std::thread::id io_thread{};
    std::thread::id worker_thread{};
    std::atomic<bool> slow_finished{false};

    const MethodHandler slow_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        {
            const std::lock_guard lock(state_mu);
            worker_thread = std::this_thread::get_id();
            slow_started = true;
            state_cv.notify_all();
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds{50});
        slow_finished.store(true, std::memory_order_release);
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    const MethodHandler fast_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        {
            const auto current = std::this_thread::get_id();
            const std::lock_guard lock(state_mu);
            if (io_thread == std::thread::id{}) {
                io_thread = current;
            } else if (io_thread != current) {
                io_thread_consistent = false;
            }
        }
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured, &slow_handler, &fast_handler](
            RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kSlowOffloadMethod,
                    slow_handler,
                    te::rpc::MethodOptions{
                        .offload_to_worker = true}) &&
                server.RegisterMethod(
                    kFastInlineMethod,
                    fast_handler);
        });
    if (!Check(configured, "register offload test methods") ||
        !Check(fixture.Healthy(), "start offload test server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerOffloadClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerOffloadConnection");
    if (!Check(client.Connected(), "connect offload RPC client")) {
        return false;
    }

    const auto channel = client.Channel();
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{10};
    const RpcResult initial = te::coro::SyncWait(
        channel->Call(
            kFastInlineMethod,
            "io probe",
            call_options));

    RpcResult slow_result{
        RpcStatus::kConnectionClosed,
        {}};
    std::thread slow_caller([&]() {
        slow_result = te::coro::SyncWait(
            channel->Call(
                kSlowOffloadMethod,
                "slow",
                call_options));
    });

    const bool worker_started = WaitUntil(
        [&state_mu, &state_cv, &slow_started]() {
            std::unique_lock lock(state_mu);
            return state_cv.wait_for(
                       lock,
                       std::chrono::milliseconds{1},
                       [&slow_started]() {
                           return slow_started;
                       });
        },
        std::chrono::seconds{10});

    const auto fast_start = Clock::now();
    RpcResult fast_result{
        RpcStatus::kConnectionClosed,
        {}};
    bool fast_call_returned = false;
    try {
        fast_result = te::coro::SyncWait(
            channel->Call(
                kFastInlineMethod,
                "fast",
                call_options));
        fast_call_returned = true;
    } catch (...) {
    }
    const auto fast_latency = Clock::now() - fast_start;
    const double fast_latency_ms =
        std::chrono::duration<double, std::milli>(
            fast_latency)
            .count();
    const bool completed_while_slow_running =
        !slow_finished.load(std::memory_order_acquire);
    slow_caller.join();

    const RpcResult final_probe = te::coro::SyncWait(
        channel->Call(
            kFastInlineMethod,
            "final IO probe",
            call_options));
    const bool tasks_drained = WaitUntil(
        [&server = fixture.Server()]() {
            return server.ActiveTaskCount() == 0;
        },
        std::chrono::seconds{10});

    std::thread::id local_io_thread{};
    std::thread::id local_worker_thread{};
    bool local_io_thread_consistent = false;
    {
        const std::lock_guard lock(state_mu);
        local_io_thread = io_thread;
        local_worker_thread = worker_thread;
        local_io_thread_consistent = io_thread_consistent;
    }

    std::fprintf(
        stderr,
        "F2.2 same-connection fast RPC latency: %.3f ms\n",
        fast_latency_ms);

    client.Close();
    client_executor.Invalidate();

    return Check(worker_started, "offloaded handler did not start") &&
           Check(
               fast_call_returned &&
                   fast_result.status == RpcStatus::kOk &&
                   fast_result.payload == "fast",
               "fast RPC did not complete while slow RPC was active") &&
           Check(
               fast_latency < std::chrono::milliseconds{20},
               "fast RPC waited for the slow worker handler") &&
           Check(
               completed_while_slow_running,
               "fast RPC completed only after the slow handler finished") &&
           Check(
               slow_result.status == RpcStatus::kOk &&
                   slow_result.payload == "slow",
               "slow RPC response failed") &&
           Check(
               initial.status == RpcStatus::kOk &&
                   final_probe.status == RpcStatus::kOk,
               "server did not remain responsive after offload") &&
           Check(
               local_io_thread_consistent,
               "inline methods ran on different IO threads") &&
           Check(
               local_worker_thread != std::thread::id{} &&
                   local_worker_thread != local_io_thread,
               "offloaded handler did not run on a worker thread") &&
           Check(tasks_drained, "offloaded task did not drain");
}

bool TestOffloadedExceptionsAreIsolated() {
    TestDeadline deadline{"offloaded exception isolation"};
    RpcServerOptions options;
    options.worker_threads = 2;

    std::mutex state_mu;
    std::thread::id io_thread{};
    std::thread::id worker_thread{};
    const MethodHandler inline_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        const std::lock_guard lock(state_mu);
        io_thread = std::this_thread::get_id();
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    const MethodHandler throwing_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        {
            const std::lock_guard lock(state_mu);
            worker_thread = std::this_thread::get_id();
        }
        if (payload == "unknown") {
            throw 42;
        }
        throw std::runtime_error(
            "expected offloaded runtime error");
        co_return RpcResult{};
    };

    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured,
         &inline_handler,
         &throwing_handler](RpcServer& server) {
            const te::rpc::MethodOptions offload{
                .offload_to_worker = true};
            configured =
                server.RegisterMethod(
                    kFastInlineMethod,
                    inline_handler) &&
                server.RegisterMethod(
                    kOffloadRuntimeErrorMethod,
                    throwing_handler,
                    offload) &&
                server.RegisterMethod(
                    kOffloadUnknownExceptionMethod,
                    throwing_handler,
                    offload);
        });
    if (!Check(configured, "register offloaded throwing methods") ||
        !Check(fixture.Healthy(), "start offloaded exception server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerOffloadExceptionClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerOffloadExceptionConnection");
    if (!Check(
            client.Connected(),
            "connect offloaded exception RPC client")) {
        return false;
    }

    const auto channel = client.Channel();
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{10};
    const RpcResult probe = te::coro::SyncWait(
        channel->Call(
            kFastInlineMethod,
            "probe",
            call_options));
    const RpcResult runtime_error = te::coro::SyncWait(
        channel->Call(
            kOffloadRuntimeErrorMethod,
            "runtime",
            call_options));
    const RpcResult unknown_exception = te::coro::SyncWait(
        channel->Call(
            kOffloadUnknownExceptionMethod,
            "unknown",
            call_options));
    const RpcResult healthy = te::coro::SyncWait(
        channel->Call(
            kFastInlineMethod,
            "still healthy",
            call_options));
    const bool tasks_drained = WaitUntil(
        [&server = fixture.Server()]() {
            return server.ActiveTaskCount() == 0;
        },
        std::chrono::seconds{10});

    std::thread::id local_io_thread{};
    std::thread::id local_worker_thread{};
    {
        const std::lock_guard lock(state_mu);
        local_io_thread = io_thread;
        local_worker_thread = worker_thread;
    }

    client.Close();
    client_executor.Invalidate();

    return Check(
               probe.status == RpcStatus::kOk,
               "initial inline probe failed") &&
           Check(
               runtime_error.status ==
                   RpcStatus::kInternalError,
               "offloaded std exception was not isolated") &&
           Check(
               unknown_exception.status ==
                   RpcStatus::kInternalError,
               "offloaded unknown exception was not isolated") &&
           Check(
               healthy.status == RpcStatus::kOk &&
                   healthy.payload == "still healthy",
               "server was unhealthy after offloaded exceptions") &&
           Check(
               local_worker_thread != std::thread::id{} &&
                   local_worker_thread != local_io_thread,
               "throwing handlers did not run on a worker") &&
           Check(tasks_drained, "throwing offload task did not drain");
}

bool TestStoppedWorkerPoolFailsOffload() {
    TestDeadline deadline{"stopped worker pool offload"};
    te::coro::ThreadPoolExecutor stopped_pool{1};
    stopped_pool.Stop();

    std::atomic<bool> offloaded_handler_called{false};
    const MethodHandler offloaded_handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        offloaded_handler_called.store(
            true,
            std::memory_order_release);
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    const MethodHandler inline_handler =
        [](std::string payload) -> te::coro::Task<RpcResult> {
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    RpcServerOptions options;
    options.worker_pool = &stopped_pool;
    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured,
         &offloaded_handler,
         &inline_handler](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kStoppedPoolMethod,
                    offloaded_handler,
                    te::rpc::MethodOptions{
                        .offload_to_worker = true}) &&
                server.RegisterMethod(
                    kFastInlineMethod,
                    inline_handler);
        });
    if (!Check(configured, "register stopped-pool methods") ||
        !Check(fixture.Healthy(), "start stopped-pool server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerStoppedPoolClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerStoppedPoolConnection");
    if (!Check(
            client.Connected(),
            "connect stopped-pool RPC client")) {
        return false;
    }

    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{10};
    const RpcResult rejected = te::coro::SyncWait(
        client.Channel()->Call(
            kStoppedPoolMethod,
            "reject",
            call_options));
    const RpcResult healthy = te::coro::SyncWait(
        client.Channel()->Call(
            kFastInlineMethod,
            "healthy",
            call_options));
    const bool tasks_drained = WaitUntil(
        [&server = fixture.Server()]() {
            return server.ActiveTaskCount() == 0;
        },
        std::chrono::seconds{10});

    client.Close();
    client_executor.Invalidate();

    return Check(
               rejected.status == RpcStatus::kInternalError,
               "stopped worker pool did not fail the offload") &&
           Check(
               !offloaded_handler_called.load(
                   std::memory_order_acquire),
               "handler ran despite the stopped worker pool") &&
           Check(
               healthy.status == RpcStatus::kOk &&
                   healthy.payload == "healthy",
               "server was unhealthy after a failed offload") &&
           Check(
               tasks_drained,
               "stopped-pool offload task did not drain");
}

bool TestExternalWorkerPoolIsBorrowed() {
    TestDeadline deadline{"external worker pool ownership"};
    te::coro::ThreadPoolExecutor external_pool{1};

    std::mutex state_mu;
    std::condition_variable state_cv;
    bool first_probe_finished = false;
    bool second_probe_finished = false;
    std::thread::id pool_thread{};
    external_pool.Post([&]() {
        {
            const std::lock_guard lock(state_mu);
            pool_thread = std::this_thread::get_id();
            first_probe_finished = true;
            state_cv.notify_all();
        }
    });

    RpcServerOptions options;
    options.worker_pool = &external_pool;
    options.worker_threads = 2;
    std::thread::id handler_thread{};
    const MethodHandler handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        {
            const std::lock_guard lock(state_mu);
            handler_thread = std::this_thread::get_id();
        }
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };
    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured, &handler](RpcServer& server) {
            configured = server.RegisterMethod(
                kExternalPoolMethod,
                handler,
                te::rpc::MethodOptions{
                    .offload_to_worker = true});
        });
    if (!Check(configured, "register external pool method") ||
        !Check(fixture.Healthy(), "start external pool server")) {
        return false;
    }

    RpcResult result{
        RpcStatus::kConnectionClosed,
        {}};
    {
        te::net::EventLoopThread client_thread(
            nullptr,
            "RpcServerExternalPoolClient");
        te::net::EventLoop* client_loop =
            client_thread.StartLoop();
        te::rpc::EventLoopExecutor client_executor(client_loop);
        LoopbackClient client(
            client_loop,
            client_executor,
            fixture.Port(),
            "RpcServerExternalPoolConnection");
        if (!Check(
                client.Connected(),
                "connect external pool RPC client")) {
            return false;
        }

        CallOptions call_options;
        call_options.timeout = std::chrono::seconds{10};
        result = te::coro::SyncWait(
            client.Channel()->Call(
                kExternalPoolMethod,
                "borrowed",
                call_options));
        client.Close();
        client_executor.Invalidate();
    }

    fixture.Server().Stop();
    bool accepted_after_stop = false;
    try {
        external_pool.Post([&]() {
            {
                const std::lock_guard lock(state_mu);
                second_probe_finished = true;
                state_cv.notify_all();
            }
        });
        accepted_after_stop = true;
    } catch (...) {
    }
    const bool pool_usable_after_stop = WaitUntil(
        [&state_mu, &state_cv, &second_probe_finished]() {
            std::unique_lock lock(state_mu);
            return state_cv.wait_for(
                lock,
                std::chrono::milliseconds{1},
                [&second_probe_finished]() {
                    return second_probe_finished;
                });
        },
        std::chrono::seconds{10});
    const bool first_pool_probe_finished =
        WaitUntil(
            [&state_mu, &first_probe_finished]() {
                const std::lock_guard lock(state_mu);
                return first_probe_finished;
            },
            std::chrono::seconds{10});

    std::thread::id local_pool_thread{};
    std::thread::id local_handler_thread{};
    {
        const std::lock_guard lock(state_mu);
        local_pool_thread = pool_thread;
        local_handler_thread = handler_thread;
    }

    return Check(
               first_pool_probe_finished &&
                   local_pool_thread != std::thread::id{},
               "external pool probe did not run") &&
           Check(
               result.status == RpcStatus::kOk &&
                   result.payload == "borrowed",
               "external pool RPC failed") &&
           Check(
               local_handler_thread == local_pool_thread,
               "handler did not run on the external pool") &&
           Check(
               accepted_after_stop && pool_usable_after_stop,
               "server.Stop() stopped the caller-owned pool");
}

bool TestExternalWorkerPoolDrainsOnStop() {
    TestDeadline deadline{"external pool drain on server stop"};
    te::coro::ThreadPoolExecutor external_pool{1};

    std::mutex handler_mu;
    std::condition_variable handler_cv;
    bool handler_started = false;
    bool finish_requested = false;
    bool handler_finished = false;
    const MethodHandler handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        std::unique_lock lock(handler_mu);
        handler_started = true;
        handler_cv.notify_all();
        handler_cv.wait(lock, [&finish_requested]() {
            return finish_requested;
        });
        handler_finished = true;
        lock.unlock();
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    RpcServerOptions options;
    options.worker_pool = &external_pool;
    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured, &handler](RpcServer& server) {
            configured = server.RegisterMethod(
                kLoopStopOffloadMethod,
                handler,
                te::rpc::MethodOptions{
                    .offload_to_worker = true});
        });
    if (!Check(
            configured,
            "register external-pool drain method") ||
        !Check(
            fixture.Healthy(),
            "start external-pool drain server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerExternalDrainClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerExternalDrainConnection");
    if (!Check(
            client.Connected(),
            "connect external-pool drain client")) {
        return false;
    }

    const auto channel = client.Channel();
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{20};
    bool call_returned = false;
    std::thread caller([&]() {
        try {
            (void)te::coro::SyncWait(
                channel->Call(
                    kLoopStopOffloadMethod,
                    "drain",
                    call_options));
        } catch (...) {
        }
        call_returned = true;
    });

    const bool started = WaitUntil(
        [&handler_mu, &handler_cv, &handler_started]() {
            std::unique_lock lock(handler_mu);
            return handler_cv.wait_for(
                lock,
                std::chrono::milliseconds{1},
                [&handler_started]() {
                    return handler_started;
                });
        },
        std::chrono::seconds{10});

    std::atomic<bool> stop_invoked{false};
    std::atomic<bool> stop_completed{false};
    std::atomic<bool> stop_called_outside_loop{false};
    std::thread stopper([&]() {
        stop_called_outside_loop.store(
            !fixture.BaseLoop()->IsInLoopThread(),
            std::memory_order_release);
        stop_invoked.store(true, std::memory_order_release);
        fixture.Server().Stop();
        stop_completed.store(true, std::memory_order_release);
    });

    const bool stop_started = WaitUntil(
        [&stop_invoked]() {
            return stop_invoked.load(std::memory_order_acquire);
        },
        std::chrono::seconds{10});
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    {
        const std::lock_guard lock(handler_mu);
        finish_requested = true;
        handler_cv.notify_all();
    }

    stopper.join();
    caller.join();

    std::atomic<bool> second_probe_finished{false};
    bool accepted_after_stop = false;
    try {
        external_pool.Post([&]() {
            second_probe_finished.store(
                true,
                std::memory_order_release);
        });
        accepted_after_stop = true;
    } catch (...) {
    }
    const bool pool_usable_after_stop = accepted_after_stop &&
        WaitUntil(
            [&second_probe_finished]() {
                return second_probe_finished.load(
                    std::memory_order_acquire);
            },
            std::chrono::seconds{10});

    bool local_handler_finished = false;
    {
        const std::lock_guard lock(handler_mu);
        local_handler_finished = handler_finished;
    }
    const bool active_tasks_drained =
        fixture.Server().ActiveTaskCount() == 0;

    client.Close();
    client_executor.Invalidate();

    return Check(started, "external-pool drain handler did not start") &&
           Check(
               stop_started &&
                   stop_called_outside_loop.load(
                       std::memory_order_acquire),
               "server.Stop() was not called outside the loop thread") &&
           Check(
               local_handler_finished,
               "external-pool handler did not finish during Stop()") &&
           Check(
               stop_completed.load(std::memory_order_acquire),
               "server.Stop() did not complete external-pool drain") &&
           Check(
               call_returned,
               "external-pool RPC did not finish during Stop()") &&
           Check(
               active_tasks_drained,
               "external-pool offload task remained active") &&
           Check(
               pool_usable_after_stop,
               "server.Stop() stopped the caller-owned pool");
}

bool TestLoopStopWhileOffloadedHandlerRuns() {
    TestDeadline deadline{"loop stop during offloaded handler"};
    RpcServerOptions options;
    options.worker_threads = 1;

    std::mutex handler_mu;
    std::condition_variable handler_cv;
    bool handler_started = false;
    bool finish_requested = false;
    bool handler_finished = false;
    const MethodHandler handler =
        [&](std::string payload) -> te::coro::Task<RpcResult> {
        std::unique_lock lock(handler_mu);
        handler_started = true;
        handler_cv.notify_all();
        handler_cv.wait(lock, [&finish_requested]() {
            return finish_requested;
        });
        handler_finished = true;
        lock.unlock();
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured, &handler](RpcServer& server) {
            configured = server.RegisterMethod(
                kLoopStopOffloadMethod,
                handler,
                te::rpc::MethodOptions{
                    .offload_to_worker = true});
        });
    if (!Check(configured, "register loop-stop method") ||
        !Check(fixture.Healthy(), "start loop-stop server")) {
        return false;
    }

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerLoopStopClient");
    te::net::EventLoop* client_loop =
        client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    LoopbackClient client(
        client_loop,
        client_executor,
        fixture.Port(),
        "RpcServerLoopStopConnection");
    if (!Check(client.Connected(), "connect loop-stop RPC client")) {
        return false;
    }

    const auto channel = client.Channel();
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{20};
    bool call_returned = false;
    std::thread caller([&]() {
        try {
            (void)te::coro::SyncWait(
                channel->Call(
                    kLoopStopOffloadMethod,
                    "stop race",
                    call_options));
        } catch (...) {
        }
        call_returned = true;
    });

    const bool started = WaitUntil(
        [&handler_mu, &handler_cv, &handler_started]() {
            std::unique_lock lock(handler_mu);
            return handler_cv.wait_for(
                lock,
                std::chrono::milliseconds{1},
                [&handler_started]() {
                    return handler_started;
                });
        },
        std::chrono::seconds{10});

    std::atomic<bool> stop_invoked{false};
    std::atomic<bool> stop_completed{false};
    std::atomic<bool> stop_called_outside_loop{false};
    std::thread stopper([&]() {
        stop_called_outside_loop.store(
            !fixture.BaseLoop()->IsInLoopThread(),
            std::memory_order_release);
        stop_invoked.store(true, std::memory_order_release);
        fixture.Server().Stop();
        stop_completed.store(true, std::memory_order_release);
    });

    const bool stop_started = WaitUntil(
        [&stop_invoked]() {
            return stop_invoked.load(std::memory_order_acquire);
        },
        std::chrono::seconds{10});
    {
        const std::lock_guard lock(handler_mu);
        finish_requested = true;
        handler_cv.notify_all();
    }

    stopper.join();
    caller.join();
    const bool server_disconnected = WaitUntil(
        [&client]() { return client.Channel() == nullptr; },
        std::chrono::seconds{10});

    bool local_handler_finished = false;
    {
        const std::lock_guard lock(handler_mu);
        local_handler_finished = handler_finished;
    }
    const bool local_stop_completed =
        stop_completed.load(std::memory_order_acquire);
    const bool active_tasks_drained =
        fixture.Server().ActiveTaskCount() == 0;

    client.Close();
    client_executor.Invalidate();

    return Check(started, "offloaded stop-race handler did not start") &&
           Check(
               stop_started &&
                   stop_called_outside_loop.load(
                       std::memory_order_acquire),
               "server.Stop() was not called outside the loop thread") &&
           Check(
               server_disconnected,
               "server.Stop() did not invalidate/close the IO loop path") &&
           Check(
               local_handler_finished,
               "offloaded handler did not finish after loop stop") &&
           Check(
               local_stop_completed,
               "server.Stop() hung while switching back to a dead loop") &&
           Check(
               call_returned,
               "blocked RPC did not finish after loop stop") &&
           Check(
               active_tasks_drained,
               "loop-stop offload task remained active");
}

te::coro::Task<void> IssueStopDrainCall(
    std::shared_ptr<RpcChannel> channel,
    bool throwing,
    std::string payload,
    std::atomic<std::size_t>& normal_ok,
    std::atomic<std::size_t>& throwing_ok,
    std::atomic<std::size_t>& unexpected) {
    const std::string expected = payload;
    CallOptions call_options;
    call_options.timeout = std::chrono::seconds{20};
    try {
        const RpcResult result = co_await channel->Call(
            throwing ? kStopThrowMethod : kStopSlowMethod,
            std::move(payload),
            call_options);
        if (throwing) {
            throwing_ok.fetch_add(
                result.status == RpcStatus::kInternalError ? 1 : 0,
                std::memory_order_relaxed);
            unexpected.fetch_add(
                result.status == RpcStatus::kInternalError ? 0 : 1,
                std::memory_order_relaxed);
        } else {
            const bool ok =
                result.status == RpcStatus::kOk &&
                result.payload == expected;
            normal_ok.fetch_add(
                ok ? 1 : 0,
                std::memory_order_relaxed);
            unexpected.fetch_add(
                ok ? 0 : 1,
                std::memory_order_relaxed);
        }
    } catch (...) {
        unexpected.fetch_add(1, std::memory_order_relaxed);
    }
}

bool TestStopAndDrain500SlowRequestsConcurrent() {
    TestDeadline deadline{"idempotent StopAndDrain with 500 requests"};

    te::net::EventLoopThread async_thread(
        nullptr,
        "RpcServerStopDrainAsync");
    te::rpc::EventLoopExecutor async_executor(
        async_thread.StartLoop());
    std::atomic<std::size_t> in_flight{0};
    std::atomic<bool> release_handlers{false};

    const MethodHandler slow_handler =
        [&async_executor, &in_flight, &release_handlers](
            std::string payload) -> te::coro::Task<RpcResult> {
        in_flight.fetch_add(1, std::memory_order_release);
        while (!release_handlers.load(std::memory_order_acquire)) {
            co_await te::rpc::AsyncSleep(
                async_executor,
                std::chrono::milliseconds{10});
        }
        in_flight.fetch_sub(1, std::memory_order_release);
        if (payload.starts_with("throw:")) {
            throw std::runtime_error("expected in-flight stop error");
        }
        co_return RpcResult{
            RpcStatus::kOk,
            std::move(payload)};
    };

    RpcServerOptions options;
    options.io_threads = 4;
    options.name = "RpcServerStopDrain";
    bool configured = false;
    ServerFixture fixture(
        options,
        [&configured, &slow_handler](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()) &&
                server.RegisterMethod(
                    kStopSlowMethod,
                    slow_handler) &&
                server.RegisterMethod(
                    kStopThrowMethod,
                    slow_handler);
        });
    if (!Check(configured, "register stop-and-drain methods") ||
        !Check(fixture.Healthy(), "start stop-and-drain server")) {
        async_executor.Invalidate();
        return false;
    }

    RpcServer& server = fixture.Server();
    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerStopDrainClient");
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);

    constexpr std::size_t kConnectionCount = 10;
    constexpr std::size_t kRequestCount = 500;
    constexpr std::size_t kNormalCount = 450;
    constexpr std::size_t kThrowCount = 50;
    std::vector<std::unique_ptr<LoopbackClient>> clients;
    std::vector<std::shared_ptr<RpcChannel>> channels;
    clients.reserve(kConnectionCount);
    channels.reserve(kConnectionCount);
    bool clients_connected = true;
    for (std::size_t index = 0;
         index < kConnectionCount;
         ++index) {
        clients.emplace_back(std::make_unique<LoopbackClient>(
            client_loop,
            client_executor,
            fixture.Port(),
            "RpcServerStopDrainClient-" +
                std::to_string(index)));
        clients_connected =
            clients_connected && clients.back()->Connected();
        channels.push_back(clients.back()->Channel());
    }
    if (!Check(clients_connected, "connect stop-and-drain clients")) {
        clients.clear();
        client_executor.Invalidate();
        async_executor.Invalidate();
        return false;
    }

    te::coro::AsyncScope calls;
    std::atomic<std::size_t> normal_ok{0};
    std::atomic<std::size_t> throwing_ok{0};
    std::atomic<std::size_t> unexpected{0};
    for (std::size_t index = 0;
         index < kRequestCount;
         ++index) {
        const auto channel = channels[index % channels.size()];
        const bool throwing = (index % 10) == 9;
        std::string payload = throwing
            ? "throw:" + std::to_string(index)
            : "request:" + std::to_string(index);
        calls.Spawn(IssueStopDrainCall(
            channel,
            throwing,
            std::move(payload),
            normal_ok,
            throwing_ok,
            unexpected));
    }

    const bool all_in_flight = WaitUntil(
        [&in_flight]() {
            return in_flight.load(std::memory_order_acquire) ==
                   kRequestCount;
        },
        std::chrono::seconds{20});
    const bool all_tasks_active =
        server.ActiveTaskCount() == kRequestCount;

    std::atomic<std::size_t> stop_ready{0};
    std::atomic<bool> stop_go{false};
    std::atomic<std::size_t> stop_completed{0};
    std::atomic<std::size_t> stop_failures{0};
    const auto stop_call = [&]() {
        stop_ready.fetch_add(1, std::memory_order_release);
        while (!stop_go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        try {
            te::coro::SyncWait(server.StopAndDrain());
        } catch (...) {
            stop_failures.fetch_add(
                1,
                std::memory_order_relaxed);
        }
        stop_completed.fetch_add(1, std::memory_order_release);
    };
    std::jthread first_stop(stop_call);
    std::jthread second_stop(stop_call);
    while (stop_ready.load(std::memory_order_acquire) != 2) {
        std::this_thread::yield();
    }
    stop_go.store(true, std::memory_order_release);

    const bool stopping = WaitUntil(
        [&server]() { return server.IsStopping(); },
        std::chrono::seconds{10});

    RpcResult overloaded{
        RpcStatus::kConnectionClosed,
        {}};
    if (stopping) {
        CallOptions call_options;
        call_options.timeout = std::chrono::seconds{5};
        try {
            overloaded = te::coro::SyncWait(
                channels.front()->Call(
                    kEchoMethod,
                    "rejected during drain",
                    call_options));
        } catch (...) {
        }
    }

    std::atomic<bool> rejected_connected{false};
    std::atomic<bool> rejected_closed{false};
    te::net::TcpClient rejected_client(
        client_loop,
        te::net::InetAddress(
            "127.0.0.1",
            fixture.Port(),
            false),
        "RpcServerStopDrainRejectedClient");
    rejected_client.SetConnectionCallback(
        [&rejected_connected, &rejected_closed](
            const te::net::TcpConnectionPtr& conn) {
            if (conn->Connected()) {
                rejected_connected.store(
                    true,
                    std::memory_order_release);
            } else {
                rejected_closed.store(
                    true,
                    std::memory_order_release);
            }
        });
    rejected_client.Connect();
    const bool rejected_connection_closed = WaitUntil(
        [&rejected_connected, &rejected_closed]() {
            return rejected_connected.load(std::memory_order_acquire) &&
                   rejected_closed.load(std::memory_order_acquire);
        },
        std::chrono::seconds{10});

    const bool stop_waited_before_release =
        stop_completed.load(std::memory_order_acquire) == 0;
    release_handlers.store(true, std::memory_order_release);
    const bool drains_completed = WaitUntil(
        [&stop_completed]() {
            return stop_completed.load(std::memory_order_acquire) == 2;
        },
        std::chrono::seconds{20});
    first_stop.join();
    second_stop.join();

    try {
        te::coro::SyncWait(calls.Join());
    } catch (...) {
        unexpected.fetch_add(1, std::memory_order_relaxed);
    }
    te::coro::SyncWait(server.StopAndDrain());

    int restart_errno = 0;
    const bool restarted = server.Start(&restart_errno);
    const bool drained = server.ActiveTaskCount() == 0;
    const bool stopped = !server.IsStarted();

    clients.clear();
    channels.clear();
    client_executor.Invalidate();
    async_executor.Invalidate();

    return Check(all_in_flight, "500 requests did not become in flight") &&
           Check(
               all_tasks_active,
               "server did not report all 500 requests as active") &&
           Check(stopping, "StopAndDrain set the stopping bit") &&
           Check(
               overloaded.status == RpcStatus::kOverloaded,
               "existing connection was not rejected with Overloaded") &&
           Check(
               rejected_connection_closed,
               "new connection was not closed during drain") &&
           Check(
               stop_waited_before_release,
               "StopAndDrain completed before active handlers were released") &&
           Check(
               drains_completed &&
                   stop_failures.load(
                       std::memory_order_acquire) == 0,
               "concurrent StopAndDrain calls did not complete") &&
           Check(
               normal_ok.load(std::memory_order_acquire) ==
                   kNormalCount,
               "not all normal slow requests completed successfully") &&
           Check(
               throwing_ok.load(std::memory_order_acquire) ==
                   kThrowCount,
               "not all throwing slow requests completed as InternalError") &&
           Check(
               unexpected.load(std::memory_order_acquire) == 0,
               "a stop-and-drain request had an unexpected outcome") &&
           Check(drained, "StopAndDrain left active tasks behind") &&
           Check(stopped, "StopAndDrain did not clear started state") &&
           Check(
               !restarted && restart_errno == ECANCELED,
               "Start after StopAndDrain did not return ECANCELED");
}

bool TestMultiIoThreadStress() {
    TestDeadline deadline{"multi-IO-thread stress"};
    RpcServerOptions options;
    options.io_threads = 4;
    options.name = "RpcServerStress";
    bool configured = true;
    ServerFixture fixture(
        options,
        [&configured](RpcServer& server) {
            configured =
                server.RegisterMethod(
                    kEchoMethod,
                    EchoHandler()) &&
                server.RegisterMethod(
                    kRuntimeErrorMethod,
                    RuntimeErrorHandler());
        });
    if (!Check(configured, "register stress methods") ||
        !Check(fixture.Healthy(), "start multi-thread server")) {
        return false;
    }

    RpcServer& server = fixture.Server();

    te::net::EventLoopThread client_thread(
        nullptr,
        "RpcServerStressClient");
    te::net::EventLoop* client_loop = client_thread.StartLoop();
    te::rpc::EventLoopExecutor client_executor(client_loop);
    std::vector<std::unique_ptr<LoopbackClient>> clients;
    clients.reserve(4);
    for (std::size_t index = 0; index < 4; ++index) {
        clients.emplace_back(std::make_unique<LoopbackClient>(
            client_loop,
            client_executor,
            fixture.Port(),
            "RpcServerStressClient-" +
                std::to_string(index)));
        if (!Check(
                clients.back()->Connected(),
                "connect stress RPC client")) {
            return false;
        }
    }

    constexpr std::size_t kCallerCount = 8;
    constexpr std::size_t kCallsPerCaller = 50;
    std::atomic<std::size_t> ready{0};
    std::atomic<bool> release{false};
    std::atomic<std::size_t> failures{0};
    std::vector<std::jthread> callers;
    callers.reserve(kCallerCount);
    for (std::size_t caller = 0;
         caller < kCallerCount;
         ++caller) {
        callers.emplace_back([&, caller]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            const auto channel =
                clients[caller % clients.size()]->Channel();
            for (std::size_t call = 0;
                 call < kCallsPerCaller;
                 ++call) {
                const std::size_t kind = call % 5;
                CallOptions call_options;
                call_options.timeout = std::chrono::seconds{20};
                call_options.enable_crc32c =
                    ((caller + call) & 1U) == 0;

                try {
                    if (kind == 0 || kind == 1 || kind == 2) {
                        const std::string payload =
                            std::to_string(caller) + ":" +
                            std::to_string(call);
                        const RpcResult result =
                            te::coro::SyncWait(
                                channel->Call(
                                    kEchoMethod,
                                    payload,
                                    call_options));
                        if (result.status != RpcStatus::kOk ||
                            result.payload != payload) {
                            failures.fetch_add(
                                1,
                                std::memory_order_relaxed);
                        }
                    } else if (kind == 3) {
                        const RpcResult result =
                            te::coro::SyncWait(
                                channel->Call(
                                    kUnknownMethod,
                                    {},
                                    call_options));
                        if (result.status !=
                            RpcStatus::kMethodNotFound) {
                            failures.fetch_add(
                                1,
                                std::memory_order_relaxed);
                        }
                    } else {
                        const RpcResult result =
                            te::coro::SyncWait(
                                channel->Call(
                                    kRuntimeErrorMethod,
                                    {},
                                    call_options));
                        if (result.status !=
                            RpcStatus::kInternalError) {
                            failures.fetch_add(
                                1,
                                std::memory_order_relaxed);
                        }
                    }
                } catch (...) {
                    failures.fetch_add(
                        1,
                        std::memory_order_relaxed);
                }
            }
        });
    }

    while (ready.load(std::memory_order_acquire) != kCallerCount) {
        std::this_thread::yield();
    }
    release.store(true, std::memory_order_release);
    for (auto& caller : callers) {
        caller.join();
    }

    const bool tasks_drained = WaitUntil(
        [&server]() { return server.ActiveTaskCount() == 0; },
        std::chrono::seconds{10});
    clients.clear();
    client_executor.Invalidate();

    return Check(
               failures.load(std::memory_order_relaxed) == 0,
               "stress calls returned unexpected outcomes") &&
           Check(
               tasks_drained,
               "stress left active tasks behind");
}

}  // namespace

int main() {
    const std::vector<
        std::pair<const char*, std::function<bool()>>> tests{
        {"RegistrationAndLifecycle", TestRegistrationAndLifecycle},
        {"RejectsInvalidInflightResumeWatermark",
         TestRejectsInvalidInflightResumeWatermark},
        {"StartFailureCanRetry", TestStartFailureCanRetry},
        {"HeartbeatReapsSilentPeer",
         TestHeartbeatReapsSilentPeer},
        {"HeartbeatKeepsResponsivePeerAlive",
         TestHeartbeatKeepsResponsivePeerAlive},
        {"InflightBackpressureHysteresis",
         TestInflightBackpressureHysteresis},
        {"OutputHighWaterMarkBackpressure",
         TestOutputHighWaterMarkBackpressure},
        {"UnknownMethodAndExceptionIsolation",
         TestUnknownMethodAndExceptionIsolation},
        {"AsyncExceptionIsolation",
         TestAsyncExceptionIsolation},
        {"OffloadedSlowRpcDoesNotBlockSameLoop",
         TestOffloadedSlowRpcDoesNotBlockSameLoop},
        {"OffloadedExceptionsAreIsolated",
         TestOffloadedExceptionsAreIsolated},
        {"StoppedWorkerPoolFailsOffload",
         TestStoppedWorkerPoolFailsOffload},
        {"ExternalWorkerPoolIsBorrowed",
         TestExternalWorkerPoolIsBorrowed},
        {"ExternalWorkerPoolDrainsOnStop",
         TestExternalWorkerPoolDrainsOnStop},
        {"LoopStopWhileOffloadedHandlerRuns",
         TestLoopStopWhileOffloadedHandlerRuns},
        {"StopAndDrain500SlowRequestsConcurrent",
         TestStopAndDrain500SlowRequestsConcurrent},
        {"MultiIoThreadStress", TestMultiIoThreadStress},
    };

    for (const auto& [name, test] : tests) {
        if (!test()) {
            std::fprintf(
                stderr,
                "rpc_server_test case failed: %s\n",
                name);
            return 1;
        }
    }
    std::puts("rpc_server_test passed");
    return 0;
}
