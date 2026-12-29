#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "raftkv/net/event_loop.h"
#include "raftproxy/coro/executor.h"
#include "raftproxy/protocol/resp_parser.h"
#include "raftproxy/server/client_session.h"
#include "raftproxy/server/rate_limiter.h"
#include "raftproxy/server/session_handler.h"
#include "raftproxy/server/te_net_proxy_server.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"

namespace raftproxy {
namespace {

// 连接监听端口；可选在 connect 前设置客户端接收缓冲以构造慢读场景。
int ConnectTo(uint16_t port, int recv_buffer_bytes = 0) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  if (recv_buffer_bytes > 0) {
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &recv_buffer_bytes,
                 sizeof(recv_buffer_bytes));
  }
  timeval timeout{};
  timeout.tv_sec = 2;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&address),
                sizeof(address)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

bool WriteAll(int fd, std::string_view text) {
  std::size_t written = 0;
  while (written < text.size()) {
    const ssize_t count = ::send(
        fd, text.data() + written, text.size() - written, MSG_NOSIGNAL);
    if (count <= 0) {
      return false;
    }
    written += static_cast<std::size_t>(count);
  }
  return true;
}

// 读取至多 expected 字节；遇到 EOF/超时提前返回已读内容。
std::string ReadBytes(int fd, std::size_t expected) {
  std::string result;
  result.resize(expected);
  std::size_t read_bytes = 0;
  while (read_bytes < expected) {
    const ssize_t count = ::recv(
        fd, result.data() + read_bytes, expected - read_bytes, 0);
    if (count <= 0) {
      result.resize(read_bytes);
      break;
    }
    read_bytes += static_cast<std::size_t>(count);
  }
  return result;
}

template <typename Predicate>
bool WaitUntil(Predicate predicate, int timeout_ms = 5000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

// 按 RESP 边界读取一个完整响应帧。
std::string ReadRespFrame(int fd) {
  std::string data;
  char buffer[4096];
  while (true) {
    RespValue value;
    std::size_t consumed = 0;
    if (TryParse(data, &value, &consumed) == ParseResult::kOk) {
      return data.substr(0, consumed);
    }
    const ssize_t count = ::recv(fd, buffer, sizeof(buffer), 0);
    if (count <= 0) {
      break;
    }
    data.append(buffer, static_cast<std::size_t>(count));
  }
  return data;
}

// 构造带唯一序号的 ECHO 命令，便于校验响应 FIFO 顺序。
std::string MakeEchoCommand(int index) {
  const std::string arg = std::to_string(index);
  return "*2\r\n$4\r\nECHO\r\n$" + std::to_string(arg.size()) +
         "\r\n" + arg + "\r\n";
}

// 构造 LargeResponseSession 对应的预期大负载响应帧。
std::string MakeLargeReply(int index, std::size_t payload_size) {
  std::string payload = std::to_string(index);
  payload.resize(payload_size, 'x');
  return "$" + std::to_string(payload_size) + "\r\n" + payload +
         "\r\n";
}

// 记录 SessionHandler 生命周期各阶段所在线程，用于归属断言。
struct ThreadAudit {
  std::mutex mutex;
  std::thread::id backend_thread;
  std::size_t constructed = 0;
  std::size_t executed = 0;
  std::size_t destroyed = 0;
  std::size_t mismatches = 0;

  void Record(std::size_t* counter) {
    std::lock_guard<std::mutex> lock(mutex);
    if (std::this_thread::get_id() != backend_thread) {
      ++mismatches;
    }
    ++*counter;
  }
};

class TestSession final : public SessionHandler {
 public:
  explicit TestSession(std::size_t id,
                       std::shared_ptr<ThreadAudit> audit = nullptr)
      : id_(id), audit_(std::move(audit)) {
    if (audit_) {
      audit_->Record(&audit_->constructed);
    }
  }

  ~TestSession() override {
    if (audit_) {
      audit_->Record(&audit_->destroyed);
    }
  }

  Task<RespValue> Execute(const RespValue& command) override {
    if (audit_) {
      audit_->Record(&audit_->executed);
    }
    RespValue response;
    if (command.type == RespType::kArray && !command.elements.empty() &&
        command.elements[0].text == "ID") {
      response.type = RespType::kBulkString;
      response.text = std::to_string(id_);
    } else if (command.type == RespType::kArray &&
               command.elements.size() >= 2 &&
               command.elements[0].text == "ECHO") {
      response.type = RespType::kBulkString;
      response.text = command.elements[1].text;
    } else {
      response.type = RespType::kSimpleString;
      response.text = "PONG";
    }
    co_return response;
  }

 private:
  std::size_t id_;
  std::shared_ptr<ThreadAudit> audit_;
};

// 模拟慢命令，确保执行耗时超过慢查询阈值。
class SlowSession final : public SessionHandler {
 public:
  Task<RespValue> Execute(const RespValue&) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    RespValue response;
    response.type = RespType::kSimpleString;
    response.text = "PONG";
    co_return response;
  }
};

// 返回固定大负载并可选延迟，用于确定性构造慢读背压场景。
class LargeResponseSession final : public SessionHandler {
 public:
  LargeResponseSession(std::size_t payload_size,
                       std::shared_ptr<std::atomic<std::size_t>> executed,
                       int delay_ms)
      : payload_size_(payload_size),
        executed_(std::move(executed)),
        delay_ms_(delay_ms) {}

  Task<RespValue> Execute(const RespValue& command) override {
    executed_->fetch_add(1, std::memory_order_relaxed);
    if (delay_ms_ > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
    }
    std::string payload;
    if (command.type == RespType::kArray &&
        command.elements.size() >= 2) {
      payload = command.elements[1].text;
    }
    payload.resize(payload_size_, 'x');
    RespValue response;
    response.type = RespType::kBulkString;
    response.text = std::move(payload);
    co_return response;
  }

 private:
  std::size_t payload_size_;
  std::shared_ptr<std::atomic<std::size_t>> executed_;
  int delay_ms_;
};

// ClientSession 鉴权测试用最小依赖桩。
class StubCommandExecutor final : public CommandExecutor {
 public:
  Task<RespValue> Execute(const RespValue&) override {
    RespValue response;
    response.type = RespType::kSimpleString;
    response.text = "PONG";
    co_return response;
  }
};

class FixedTimestampOracle final : public TxnTimestampOracle {
 public:
  Task<StatusOr<std::uint64_t>> GetTimestamp() override {
    co_return std::uint64_t{1};
  }
};

class StubTxnBackend final : public TxnBackend,
                             public TxnCoordinatorBackend {
 public:
  Task<StatusOr<KvResponse>> Get(std::string_view) override {
    KvResponse response;
    response.status = KvResponseStatus::kNotFound;
    co_return response;
  }

  Task<StatusOr<KvScanResult>> Scan(std::string_view,
                                    std::string_view,
                                    std::size_t) override {
    co_return KvScanResult{};
  }

  Task<StatusOr<RegionRoute>> LocateRegion(
      std::string_view) override {
    co_return RegionRoute{};
  }

  Task<StatusOr<KvResponse>> Get(std::string_view,
                                 std::string_view) override {
    KvResponse response;
    response.status = KvResponseStatus::kNotFound;
    co_return response;
  }

  Task<raftkv::Status> AtomicBatch(
      std::string_view, std::vector<KvWriteEntry>,
      std::vector<KvCondition>) override {
    co_return raftkv::Status::OK();
  }
};

class NoopLockResolver final : public TxnLockResolver {
 public:
  Task<raftkv::Status> Resolve(std::string_view,
                               const MvccLockRecord&,
                               std::string_view,
                               std::uint64_t) override {
    co_return raftkv::Status::OK();
  }
};

struct ClientSessionDeps {
  StubCommandExecutor executor;
  FixedTimestampOracle oracle;
  StubTxnBackend backend;
  NoopLockResolver resolver;
  TxnCoordinator coordinator;

  ClientSessionDeps() : coordinator(&oracle, &backend, &resolver) {}
};

// 首条命令抛异常，后续命令正常响应。
class ThrowingSession final : public SessionHandler {
 public:
  Task<RespValue> Execute(const RespValue&) override {
    if (fail_next_.exchange(false, std::memory_order_acq_rel)) {
      throw std::runtime_error("boom");
    }
    RespValue response;
    response.type = RespType::kSimpleString;
    response.text = "PONG";
    co_return response;
  }

 private:
  std::atomic<bool> fail_next_{true};
};

// 在 AsyncEvent 上挂起，直到测试显式放行。
class SuspendedSession final : public SessionHandler {
 public:
  SuspendedSession(std::shared_ptr<AsyncEvent> gate,
                   std::shared_ptr<std::atomic<bool>> entered,
                   std::shared_ptr<std::atomic<bool>> finished)
      : gate_(std::move(gate)),
        entered_(std::move(entered)),
        finished_(std::move(finished)) {}

  Task<RespValue> Execute(const RespValue&) override {
    entered_->store(true, std::memory_order_release);
    co_await gate_->Wait();
    finished_->store(true, std::memory_order_release);
    RespValue response;
    response.type = RespType::kSimpleString;
    response.text = "DRAINED";
    co_return response;
  }

 private:
  std::shared_ptr<AsyncEvent> gate_;
  std::shared_ptr<std::atomic<bool>> entered_;
  std::shared_ptr<std::atomic<bool>> finished_;
};

// 独立的双 Loop 测试夹具：先停服务，再停后端，最后停前端。
class TeNetProxyServerTest : public ::testing::Test {
 protected:
  TeNetProxyServerTest() {
    frontend_loop_ = frontend_thread_.StartLoop();
    backend_thread_ = std::thread([this] {
      raftkv::EventLoop loop;
      {
        std::lock_guard<std::mutex> lock(backend_mutex_);
        backend_loop_ = &loop;
        backend_thread_id_ = std::this_thread::get_id();
        backend_ready_ = true;
      }
      backend_cv_.notify_all();
      loop.Loop();
      {
        std::lock_guard<std::mutex> lock(backend_mutex_);
        backend_loop_ = nullptr;
      }
      backend_cv_.notify_all();
    });
    std::unique_lock<std::mutex> lock(backend_mutex_);
    backend_cv_.wait(lock, [this] { return backend_ready_; });
  }

  ~TeNetProxyServerTest() override {
    // 析构顺序：服务四步停机 -> 停后端 Loop -> 停前端 Loop。
    if (server_) {
      server_->Stop();
    }
    server_.reset();
    {
      std::lock_guard<std::mutex> lock(backend_mutex_);
      if (backend_loop_ != nullptr) {
        backend_loop_->Quit();
      }
    }
    if (backend_thread_.joinable()) {
      backend_thread_.join();
    }
  }

  bool StartServer(TeNetProxyServer::SessionFactory factory,
                   TokenBucketRateLimiter* limiter = nullptr,
                   TeNetProxyServerOptions options = {}) {
    options.listen_ip = "127.0.0.1";
    options.port = 0;
    server_ = std::make_unique<TeNetProxyServer>(
        frontend_loop_, backend_loop_, std::move(options),
        std::move(factory), limiter);
    return server_->Start().ok();
  }

  // 在 backend_loop 线程同步创建对象（AsyncEvent 等）。
  template <typename Fn>
  void RunOnBackend(Fn fn) {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    backend_loop_->QueueInLoop([&] {
      fn();
      {
        std::lock_guard<std::mutex> lock(mutex);
        done = true;
        // 持锁通知，避免等待方提前返回并销毁栈上条件变量。
        cv.notify_all();
      }
    });
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&done] { return done; });
  }

  // 在 frontend_loop 线程同步执行 fn。
  template <typename Fn>
  void RunOnFrontend(Fn fn) {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    frontend_loop_->QueueInLoop([&] {
      fn();
      {
        std::lock_guard<std::mutex> lock(mutex);
        done = true;
        // 持锁通知，避免等待方提前返回并销毁栈上条件变量。
        cv.notify_all();
      }
    });
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&done] { return done; });
  }

  // 端到端验证慢读者背压：暂停流水线、按序恢复并清零在途计数。
  void RunSlowReaderBackpressureRoundTrip(
      TeNetProxyServerOptions options) {
    constexpr std::size_t kPayloadSize = 256U * 1024U;
    constexpr int kCommandCount = 40;
    options.high_water_mark = 4U * 1024U;
    auto executed = std::make_shared<std::atomic<std::size_t>>(0);
    ASSERT_TRUE(StartServer(
        [executed, kPayloadSize] {
          return std::unique_ptr<SessionHandler>(
              std::make_unique<LargeResponseSession>(
                  kPayloadSize, executed, 1));
        },
        nullptr, options));

    const int fd = ConnectTo(server_->Port(), 4 * 1024);
    ASSERT_GE(fd, 0);
    std::string burst;
    std::string expected;
    for (int index = 0; index < kCommandCount; ++index) {
      burst += MakeEchoCommand(index);
      expected += MakeLargeReply(index, kPayloadSize);
    }
    ASSERT_TRUE(WriteAll(fd, burst));
    ASSERT_TRUE(WaitUntil(
        [&] { return server_->HighWaterMarkEventCount() >= 1U; }));
    // 等待已启动的在途 Drain 收尾，确保后续命令不再被执行。
    ASSERT_TRUE(WaitUntil(
        [&] { return server_->InFlightTaskCount() == 0U; }));
    const std::size_t stalled_executed =
        executed->load(std::memory_order_relaxed);
    EXPECT_LT(stalled_executed,
              static_cast<std::size_t>(kCommandCount));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(executed->load(std::memory_order_relaxed),
              stalled_executed);

    // 背压暂停期间继续发送第二批命令，验证全部响应按严格 FIFO 顺序返回。
    constexpr int kFollowUpCount = 10;
    std::string follow_up;
    for (int index = kCommandCount;
         index < kCommandCount + kFollowUpCount; ++index) {
      follow_up += MakeEchoCommand(index);
      expected += MakeLargeReply(index, kPayloadSize);
    }
    ASSERT_TRUE(WriteAll(fd, follow_up));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(executed->load(std::memory_order_relaxed),
              stalled_executed);

    // 客户端读空响应后应完整恢复，且 FIFO 顺序与内容完全一致。
    const std::string received = ReadBytes(fd, expected.size());
    ASSERT_EQ(received.size(), expected.size());
    EXPECT_EQ(received, expected);
    ASSERT_TRUE(WaitUntil(
        [&] { return server_->BackpressureResumeCount() >= 1U; }));
    ASSERT_TRUE(WaitUntil(
        [&] { return server_->InFlightTaskCount() == 0U; }));
    ::close(fd);
    server_->Stop();
    EXPECT_EQ(server_->ActiveSessionCount(), 0U);
    EXPECT_EQ(server_->InFlightTaskCount(), 0U);
  }

  // 背压暂停状态下调用 Stop，验证停机不挂起且资源回收干净。
  void RunStopWhileBackpressured(TeNetProxyServerOptions options) {
    options.high_water_mark = 4U * 1024U;
    constexpr std::size_t kPayloadSize = 256U * 1024U;
    constexpr int kCommandCount = 40;
    auto executed = std::make_shared<std::atomic<std::size_t>>(0);
    ASSERT_TRUE(StartServer(
        [executed, kPayloadSize] {
          return std::unique_ptr<SessionHandler>(
              std::make_unique<LargeResponseSession>(
                  kPayloadSize, executed, 1));
        },
        nullptr, options));

    const int fd = ConnectTo(server_->Port(), 4 * 1024);
    ASSERT_GE(fd, 0);
    std::string burst;
    for (int index = 0; index < kCommandCount; ++index) {
      burst += MakeEchoCommand(index);
    }
    ASSERT_TRUE(WriteAll(fd, burst));
    ASSERT_TRUE(WaitUntil(
        [&] { return server_->HighWaterMarkEventCount() >= 1U; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    server_->Stop();
    EXPECT_EQ(server_->ActiveSessionCount(), 0U);
    EXPECT_EQ(server_->InFlightTaskCount(), 0U);
    ::close(fd);
  }

  te::net::EventLoopThread frontend_thread_;
  te::net::EventLoop* frontend_loop_ = nullptr;

  std::thread backend_thread_;
  std::mutex backend_mutex_;
  std::condition_variable backend_cv_;
  bool backend_ready_ = false;
  raftkv::EventLoop* backend_loop_ = nullptr;
  std::thread::id backend_thread_id_;

  std::unique_ptr<TeNetProxyServer> server_;
};

constexpr const char* kPing = "*1\r\n$4\r\nPING\r\n";
constexpr const char* kId = "*1\r\n$2\r\nID\r\n";

TEST_F(TeNetProxyServerTest, HandlesSequentialPipelineSplitAndBinaryPayload) {
  auto created = std::make_shared<std::atomic<std::size_t>>(0);
  ASSERT_TRUE(StartServer([created] {
    const std::size_t id =
        created->fetch_add(1, std::memory_order_relaxed) + 1;
    return std::unique_ptr<SessionHandler>(std::make_unique<TestSession>(id));
  }));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);

  // 多条顺序请求/响应。
  ASSERT_TRUE(WriteAll(fd, kPing));
  EXPECT_EQ(ReadBytes(fd, 7), "+PONG\r\n");
  ASSERT_TRUE(WriteAll(fd, kId));
  EXPECT_EQ(ReadBytes(fd, 7), "$1\r\n1\r\n");

  // 同包 Pipeline 粘包。
  const std::string pipeline = std::string(kPing) + kPing + kId;
  ASSERT_TRUE(WriteAll(fd, pipeline));
  const std::string expected_pipeline =
      "+PONG\r\n+PONG\r\n$1\r\n1\r\n";
  EXPECT_EQ(ReadBytes(fd, expected_pipeline.size()), expected_pipeline);

  // 半包拆包：先发一半，确认无提前响应，再补全。
  const std::string echo_cmd = "*2\r\n$4\r\nECHO\r\n$5\r\nhello\r\n";
  const std::string first_half = echo_cmd.substr(0, echo_cmd.size() / 2);
  const std::string second_half = echo_cmd.substr(echo_cmd.size() / 2);
  ASSERT_TRUE(WriteAll(fd, first_half));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  char probe = 0;
  const ssize_t probe_count = ::recv(fd, &probe, 1, MSG_DONTWAIT);
  EXPECT_LT(probe_count, 0);
  ASSERT_TRUE(WriteAll(fd, second_half));
  EXPECT_EQ(ReadBytes(fd, 11), "$5\r\nhello\r\n");

  // 二进制安全负载（含 \0 与 \r\n）；显式长度避免被 \0 截断。
  const std::string binary_cmd(
      "*2\r\n$4\r\nECHO\r\n$5\r\na\0b\r\n\r\n", 25);
  const std::string binary_expected("$5\r\na\0b\r\n\r\n", 11);
  ASSERT_TRUE(WriteAll(fd, binary_cmd));
  EXPECT_EQ(ReadBytes(fd, binary_expected.size()), binary_expected);

  ::close(fd);
  server_->Stop();
}

TEST_F(TeNetProxyServerTest, RejectsProtocolErrorAndOversizedBulk) {
  ASSERT_TRUE(StartServer([] {
    return std::unique_ptr<SessionHandler>(std::make_unique<TestSession>(1));
  }));

  const std::string expected_error = "-ERR Protocol error\r\n";

  const int bad_fd = ConnectTo(server_->Port());
  ASSERT_GE(bad_fd, 0);
  ASSERT_TRUE(WriteAll(bad_fd, "bad\r\n"));
  EXPECT_EQ(ReadBytes(bad_fd, expected_error.size()), expected_error);
  char byte = 0;
  EXPECT_EQ(::recv(bad_fd, &byte, 1, 0), 0);
  ::close(bad_fd);

  // 默认 Bulk 上限 16 MiB，16777217 字节应被立即拒绝并关闭连接。
  const int large_fd = ConnectTo(server_->Port());
  ASSERT_GE(large_fd, 0);
  ASSERT_TRUE(WriteAll(large_fd, "$16777217\r\n"));
  EXPECT_EQ(ReadBytes(large_fd, expected_error.size()), expected_error);
  EXPECT_EQ(::recv(large_fd, &byte, 1, 0), 0);
  ::close(large_fd);

  server_->Stop();
}

TEST_F(TeNetProxyServerTest, SessionHandlerLifetimeRunsOnBackendLoopThread) {
  auto audit = std::make_shared<ThreadAudit>();
  audit->backend_thread = backend_thread_id_;
  auto created = std::make_shared<std::atomic<std::size_t>>(0);

  ASSERT_TRUE(StartServer([audit, created] {
    const std::size_t id =
        created->fetch_add(1, std::memory_order_relaxed) + 1;
    return std::unique_ptr<SessionHandler>(
        std::make_unique<TestSession>(id, audit));
  }));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, std::string(kPing) + kId));
  const std::string expected = "+PONG\r\n$1\r\n1\r\n";
  ASSERT_EQ(ReadBytes(fd, expected.size()), expected);
  ::close(fd);

  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(audit->mutex);
    return audit->constructed >= 1 && audit->executed >= 2 &&
           audit->destroyed >= 1;
  }));

  server_->Stop();

  std::lock_guard<std::mutex> lock(audit->mutex);
  EXPECT_EQ(audit->mismatches, 0U);
  EXPECT_GE(audit->constructed, 1U);
  EXPECT_GE(audit->executed, 2U);
  EXPECT_GE(audit->destroyed, 1U);
}

TEST_F(TeNetProxyServerTest, SurvivesAbruptConnectSendDisconnectStorm) {
  auto created = std::make_shared<std::atomic<std::size_t>>(0);
  ASSERT_TRUE(StartServer([created] {
    const std::size_t id =
        created->fetch_add(1, std::memory_order_relaxed) + 1;
    return std::unique_ptr<SessionHandler>(std::make_unique<TestSession>(id));
  }));

  constexpr int kThreads = 4;
  constexpr int kConnectionsPerThread = 20;
  const uint16_t port = server_->Port();
  std::atomic<bool> connect_failed{false};
  std::atomic<int> connected_count{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
    workers.emplace_back([&, thread_index] {
      for (int i = 0; i < kConnectionsPerThread; ++i) {
        const int fd = ConnectTo(port);
        if (fd < 0) {
          connect_failed.store(true, std::memory_order_release);
          continue;
        }
        connected_count.fetch_add(1, std::memory_order_relaxed);
        // 部分连接以 RST 骤断，制造发送与对端关闭竞争。
        if ((i + thread_index) % 2 == 0) {
          linger option{};
          option.l_onoff = 1;
          option.l_linger = 0;
          ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &option, sizeof(option));
        }
        const std::string batch =
            std::string(kPing) + kPing + kId + kPing;
        WriteAll(fd, batch);
        ::close(fd);
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  EXPECT_FALSE(connect_failed.load(std::memory_order_acquire));
  EXPECT_GE(connected_count.load(std::memory_order_relaxed),
            kThreads * kConnectionsPerThread);

  ASSERT_TRUE(WaitUntil(
      [&] {
        return server_->ActiveSessionCount() == 0 &&
               server_->InFlightTaskCount() == 0;
      },
      8000));
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
  server_->Stop();
}

TEST_F(TeNetProxyServerTest, StopDrainsInFlightAsyncCommandAndIsIdempotent) {
  auto entered = std::make_shared<std::atomic<bool>>(false);
  auto finished = std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<AsyncEvent> gate;
  RunOnBackend([&] { gate = std::make_shared<AsyncEvent>(backend_loop_); });

  ASSERT_TRUE(StartServer([gate, entered, finished] {
    return std::unique_ptr<SessionHandler>(std::make_unique<SuspendedSession>(
        gate, entered, finished));
  }));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, "*1\r\n$4\r\nWAIT\r\n"));
  ASSERT_TRUE(WaitUntil(
      [&] { return entered->load(std::memory_order_acquire); }));
  ASSERT_TRUE(WaitUntil([&] { return server_->InFlightTaskCount() >= 1; }));

  std::atomic<bool> stop_done{false};
  std::thread stop_thread([&] {
    server_->Stop();
    stop_done.store(true, std::memory_order_release);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(stop_done.load(std::memory_order_acquire));
  EXPECT_FALSE(finished->load(std::memory_order_acquire));

  // 放行挂起命令后，Stop 四步排空应全部收尾并返回。
  gate->Notify();
  stop_thread.join();
  EXPECT_TRUE(stop_done.load(std::memory_order_acquire));
  EXPECT_TRUE(finished->load(std::memory_order_acquire));
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);

  // 幂等 Stop。
  EXPECT_NO_THROW(server_->Stop());
  ::close(fd);
}

TEST_F(TeNetProxyServerTest, StopClosesConnectedClientAndCleansSession) {
  ASSERT_TRUE(StartServer([] {
    return std::unique_ptr<SessionHandler>(std::make_unique<TestSession>(1));
  }));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, kPing));
  EXPECT_EQ(ReadBytes(fd, 7), "+PONG\r\n");
  ASSERT_TRUE(WaitUntil([&] { return server_->ActiveSessionCount() == 1; }));

  server_->Stop();
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);

  char byte = 0;
  EXPECT_LE(::recv(fd, &byte, 1, 0), 0);
  EXPECT_NO_THROW(server_->Stop());
  ::close(fd);
}

TEST_F(TeNetProxyServerTest, AppliesTokenBucketRateLimiter) {
  TokenBucketRateLimiter limiter(2, 0.0);
  ASSERT_TRUE(
      StartServer(
          [] {
            return std::unique_ptr<SessionHandler>(
                std::make_unique<TestSession>(1));
          },
          &limiter));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, std::string(kPing) + kPing + kPing));
  const std::string expected =
      "+PONG\r\n+PONG\r\n-ERR rate limit exceeded\r\n";
  EXPECT_EQ(ReadBytes(fd, expected.size()), expected);
  ::close(fd);
  server_->Stop();
}

TEST_F(TeNetProxyServerTest, MultiIoThreadsStormAndStopPreservesBackendAffinity) {
  auto audit = std::make_shared<ThreadAudit>();
  audit->backend_thread = backend_thread_id_;
  auto created = std::make_shared<std::atomic<std::size_t>>(0);
  TeNetProxyServerOptions options;
  options.io_threads = 2;
  ASSERT_TRUE(StartServer(
      [audit, created] {
        const std::size_t id =
            created->fetch_add(1, std::memory_order_relaxed) + 1;
        return std::unique_ptr<SessionHandler>(
            std::make_unique<TestSession>(id, audit));
      },
      nullptr, options));

  constexpr int kThreads = 4;
  constexpr int kConnectionsPerThread = 12;
  const uint16_t port = server_->Port();
  std::atomic<bool> connect_failed{false};
  std::atomic<int> connected_count{0};
  std::mutex persistent_mutex;
  std::vector<int> persistent_fds;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
    workers.emplace_back([&, thread_index] {
      for (int i = 0; i < kConnectionsPerThread; ++i) {
        const int fd = ConnectTo(port);
        if (fd < 0) {
          connect_failed.store(true, std::memory_order_release);
          continue;
        }
        connected_count.fetch_add(1, std::memory_order_relaxed);
        if (i == kConnectionsPerThread - 1) {
          // 保留连接等待停机阶段统一关闭与排空。
          if (WriteAll(fd, kPing) && ReadBytes(fd, 7) == "+PONG\r\n") {
            std::lock_guard<std::mutex> lock(persistent_mutex);
            persistent_fds.push_back(fd);
          } else {
            ::close(fd);
          }
          continue;
        }
        if ((i + thread_index) % 2 == 0) {
          linger option{};
          option.l_onoff = 1;
          option.l_linger = 0;
          ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &option,
                       sizeof(option));
        }
        const std::string batch =
            std::string(kPing) + kPing + kId + kPing;
        WriteAll(fd, batch);
        ::close(fd);
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  EXPECT_FALSE(connect_failed.load(std::memory_order_acquire));
  EXPECT_GE(connected_count.load(std::memory_order_relaxed),
            kThreads * kConnectionsPerThread);
  {
    std::lock_guard<std::mutex> lock(persistent_mutex);
    EXPECT_EQ(persistent_fds.size(), static_cast<std::size_t>(kThreads));
  }

  server_->Stop();
  {
    std::lock_guard<std::mutex> lock(persistent_mutex);
    for (int fd : persistent_fds) {
      ::close(fd);
    }
  }
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);

  std::lock_guard<std::mutex> lock(audit->mutex);
  EXPECT_EQ(audit->mismatches, 0U);
  EXPECT_GE(audit->constructed, 1U);
  EXPECT_EQ(audit->constructed, audit->destroyed);
}

TEST_F(TeNetProxyServerTest, SessionFactoryFailureClosesConnectionWithoutLeak) {
  auto attempt = std::make_shared<std::atomic<int>>(0);
  ASSERT_TRUE(StartServer([attempt]() -> std::unique_ptr<SessionHandler> {
    const int index = attempt->fetch_add(1, std::memory_order_relaxed);
    if (index % 2 == 0) {
      return nullptr;
    }
    throw std::runtime_error("factory boom");
  }));

  for (int i = 0; i < 2; ++i) {
    const int fd = ConnectTo(server_->Port());
    ASSERT_GE(fd, 0);
    static_cast<void>(WriteAll(fd, kPing));
    char byte = 0;
    EXPECT_LE(::recv(fd, &byte, 1, 0), 0);
    ::close(fd);
  }
  ASSERT_TRUE(WaitUntil([&] {
    return server_->ActiveSessionCount() == 0 &&
           server_->InFlightTaskCount() == 0;
  }));
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
  EXPECT_NO_THROW(server_->Stop());
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
}

TEST_F(TeNetProxyServerTest, HandlerExecuteExceptionReturnsErrorAndKeepsServing) {
  ASSERT_TRUE(StartServer([] {
    return std::unique_ptr<SessionHandler>(
        std::make_unique<ThrowingSession>());
  }));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, kPing));
  const std::string expected_error =
      "-ERR session execution failed: boom\r\n";
  EXPECT_EQ(ReadBytes(fd, expected_error.size()), expected_error);
  ASSERT_TRUE(WriteAll(fd, kPing));
  EXPECT_EQ(ReadBytes(fd, 7), "+PONG\r\n");
  ::close(fd);

  ASSERT_TRUE(WaitUntil([&] {
    return server_->ActiveSessionCount() == 0 &&
           server_->InFlightTaskCount() == 0;
  }));
  EXPECT_NO_THROW(server_->Stop());
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
}

TEST_F(TeNetProxyServerTest, RecordsSlowLogAndServesSlowLogGetOverTcp) {
  TeNetProxyServerOptions options;
  options.slowlog_options.max_entries = 8;
  options.slowlog_options.threshold_us = 0;
  ASSERT_TRUE(StartServer(
      [] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<SlowSession>());
      },
      nullptr, options));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, kPing));
  EXPECT_EQ(ReadBytes(fd, 7), "+PONG\r\n");

  ASSERT_TRUE(WaitUntil(
      [&] { return server_->GetSlowLogEntries().size() == 1U; }));
  const std::vector<SlowLogEntry> entries = server_->GetSlowLogEntries();
  ASSERT_EQ(entries.size(), 1U);
  ASSERT_FALSE(entries[0].args.empty());
  EXPECT_EQ(entries[0].args[0], "PING");
  EXPECT_GT(entries[0].duration_us, 0U);

  // SLOWLOG GET 经 TCP 返回标准嵌套数组，且不计入慢查询。
  ASSERT_TRUE(WriteAll(
      fd,
      "*3\r\n$7\r\nSLOWLOG\r\n$3\r\nGET\r\n$1\r\n1\r\n"));
  const std::string frame = ReadRespFrame(fd);
  RespValue reply;
  std::size_t consumed = 0;
  ASSERT_EQ(TryParse(frame, &reply, &consumed), ParseResult::kOk);
  ASSERT_EQ(reply.type, RespType::kArray);
  ASSERT_EQ(reply.elements.size(), 1U);
  const RespValue& item = reply.elements[0];
  ASSERT_EQ(item.type, RespType::kArray);
  ASSERT_EQ(item.elements.size(), 4U);
  EXPECT_EQ(item.elements[0].integer, 0);
  EXPECT_GT(item.elements[2].integer, 0);
  ASSERT_EQ(item.elements[3].type, RespType::kArray);
  ASSERT_FALSE(item.elements[3].elements.empty());
  EXPECT_EQ(item.elements[3].elements[0].text, "PING");
  EXPECT_EQ(server_->GetSlowLogEntries().size(), 1U);

  ::close(fd);
  server_->Stop();
}

TEST_F(TeNetProxyServerTest, RejectsConnectionStormOverMaxConnections) {
  TeNetProxyServerOptions options;
  options.max_connections = 2;
  ASSERT_TRUE(StartServer(
      [] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<TestSession>(1));
      },
      nullptr, options));

  std::vector<int> accepted;
  for (int index = 0; index < 2; ++index) {
    const int fd = ConnectTo(server_->Port());
    ASSERT_GE(fd, 0);
    accepted.push_back(fd);
  }
  ASSERT_TRUE(WaitUntil(
      [&] { return server_->ActiveSessionCount() == 2U; }));

  constexpr int kThreads = 4;
  constexpr int kPerThread = 6;
  std::vector<std::vector<int>> extra(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
    workers.emplace_back([&, thread_index] {
      for (int index = 0; index < kPerThread; ++index) {
        const int fd = ConnectTo(server_->Port());
        if (fd >= 0) {
          extra[thread_index].push_back(fd);
        }
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  std::size_t extra_total = 0;
  for (const std::vector<int>& fds : extra) {
    extra_total += fds.size();
  }
  constexpr std::size_t kExpectedExtra =
      static_cast<std::size_t>(kThreads * kPerThread);
  EXPECT_EQ(extra_total, kExpectedExtra);

  ASSERT_TRUE(WaitUntil([&] {
    return server_->RejectedConnectionCount() >= extra_total;
  }));
  EXPECT_EQ(server_->RejectedConnectionCount(), extra_total);
  EXPECT_EQ(server_->ActiveSessionCount(), 2U);
  EXPECT_LE(server_->ActiveSessionCount(), options.max_connections);

  // 活跃连接不受风暴影响。
  ASSERT_TRUE(WriteAll(accepted[0], kPing));
  EXPECT_EQ(ReadBytes(accepted[0], 7), "+PONG\r\n");
  if (!extra[0].empty()) {
    char byte = 0;
    EXPECT_LE(::recv(extra[0][0], &byte, 1, 0), 0);
  }

  for (int fd : accepted) {
    ::close(fd);
  }
  for (const std::vector<int>& fds : extra) {
    for (int fd : fds) {
      ::close(fd);
    }
  }
  server_->Stop();
}

TEST_F(TeNetProxyServerTest, EnforcesMaxConnectionsWithMultipleIoThreads) {
  TeNetProxyServerOptions options;
  options.io_threads = 2;
  options.max_connections = 2;
  ASSERT_TRUE(StartServer(
      [] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<TestSession>(1));
      },
      nullptr, options));

  const int first = ConnectTo(server_->Port());
  const int second = ConnectTo(server_->Port());
  ASSERT_GE(first, 0);
  ASSERT_GE(second, 0);
  ASSERT_TRUE(WaitUntil(
      [&] { return server_->ActiveSessionCount() == 2U; }));

  constexpr std::size_t kExtra = 8;
  std::vector<int> extra;
  extra.reserve(kExtra);
  for (std::size_t index = 0; index < kExtra; ++index) {
    const int fd = ConnectTo(server_->Port());
    ASSERT_GE(fd, 0);
    extra.push_back(fd);
  }
  ASSERT_TRUE(WaitUntil([&] {
    return server_->RejectedConnectionCount() >= kExtra;
  }));
  EXPECT_EQ(server_->RejectedConnectionCount(), kExtra);
  EXPECT_EQ(server_->ActiveSessionCount(), 2U);

  ASSERT_TRUE(WriteAll(first, kPing));
  EXPECT_EQ(ReadBytes(first, 7), "+PONG\r\n");

  for (int fd : extra) {
    ::close(fd);
  }
  ::close(first);
  ::close(second);
  server_->Stop();
}

TEST_F(TeNetProxyServerTest, UnauthenticatedSlowLogReturnsNoAuth) {
  auto deps = std::make_shared<ClientSessionDeps>();
  TeNetProxyServerOptions options;
  options.slowlog_options.max_entries = 8;
  options.slowlog_options.threshold_us = 0;
  ASSERT_TRUE(StartServer(
      [deps] {
        auto session = std::make_unique<ClientSession>(
            &deps->executor, &deps->oracle, &deps->backend,
            &deps->resolver, &deps->coordinator);
        session->SetAuthToken("secret");
        return std::unique_ptr<SessionHandler>(std::move(session));
      },
      nullptr, options));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(
      fd, "*2\r\n$7\r\nSLOWLOG\r\n$3\r\nGET\r\n"));
  const std::string no_auth =
      "-NOAUTH Authentication required.\r\n";
  EXPECT_EQ(ReadBytes(fd, no_auth.size()), no_auth);

  ::close(fd);
  server_->Stop();
}

TEST_F(TeNetProxyServerTest, KicksIdleFrontendConnectionsOnTimeout) {
  TeNetProxyServerOptions options;
  options.idle_timeout_ms = 100;
  ASSERT_TRUE(StartServer(
      [] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<TestSession>(1));
      },
      nullptr, options));

  const int fd = ConnectTo(server_->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, kPing));
  EXPECT_EQ(ReadBytes(fd, 7), "+PONG\r\n");
  ASSERT_TRUE(WaitUntil(
      [&] { return server_->ActiveSessionCount() == 1U; }));

  // 持续有请求时刷新活跃时间，不应被踢出。
  for (int index = 0; index < 4; ++index) {
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    ASSERT_TRUE(WriteAll(fd, kPing));
    EXPECT_EQ(ReadBytes(fd, 7), "+PONG\r\n");
    EXPECT_EQ(server_->ActiveSessionCount(), 1U);
  }

  // 停止发送后超过空闲阈值，应被踢出并回收会话。
  char byte = 0;
  EXPECT_LE(::recv(fd, &byte, 1, 0), 0);
  EXPECT_TRUE(WaitUntil([&] {
    return server_->ActiveSessionCount() == 0U;
  }));
  EXPECT_EQ(server_->RejectedConnectionCount(), 0U);

  ::close(fd);
  server_->Stop();
}

TEST_F(TeNetProxyServerTest, StopBeforeStartIsIdempotent) {
  server_ = std::make_unique<TeNetProxyServer>(
      frontend_loop_, backend_loop_, TeNetProxyServerOptions{},
      [] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<TestSession>(1));
      });
  EXPECT_NO_THROW(server_->Stop());
  EXPECT_NO_THROW(server_->Stop());
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
}

TEST_F(TeNetProxyServerTest, StopAndStartRejectLoopThreadCalls) {
  ASSERT_TRUE(StartServer([] {
    return std::unique_ptr<SessionHandler>(std::make_unique<TestSession>(1));
  }));

  std::exception_ptr frontend_error;
  RunOnFrontend([&] {
    try {
      server_->Stop();
    } catch (...) {
      frontend_error = std::current_exception();
    }
  });
  ASSERT_NE(frontend_error, nullptr);
  EXPECT_THROW(std::rethrow_exception(frontend_error), std::logic_error);

  std::exception_ptr backend_error;
  RunOnBackend([&] {
    try {
      server_->Stop();
    } catch (...) {
      backend_error = std::current_exception();
    }
  });
  ASSERT_NE(backend_error, nullptr);
  EXPECT_THROW(std::rethrow_exception(backend_error), std::logic_error);

  EXPECT_NO_THROW(server_->Stop());
}

TEST_F(TeNetProxyServerTest,
       SlowReaderTriggersHysteresisBackpressureAndResumesInOrder) {
  RunSlowReaderBackpressureRoundTrip(TeNetProxyServerOptions{});
}

TEST_F(TeNetProxyServerTest,
       SlowReaderBackpressureResumesWithMultipleIoThreads) {
  TeNetProxyServerOptions options;
  options.io_threads = 2;
  RunSlowReaderBackpressureRoundTrip(options);
}

TEST_F(TeNetProxyServerTest,
       BackpressuredConnectionDoesNotBlockHealthyClient) {
  TeNetProxyServerOptions options;
  options.high_water_mark = 4U * 1024U;
  constexpr std::size_t kPayloadSize = 256U * 1024U;
  constexpr int kCommandCount = 40;
  auto executed = std::make_shared<std::atomic<std::size_t>>(0);
  ASSERT_TRUE(StartServer(
      [executed, kPayloadSize] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<LargeResponseSession>(
                kPayloadSize, executed, 1));
      },
      nullptr, options));

  const int slow_fd = ConnectTo(server_->Port(), 4 * 1024);
  ASSERT_GE(slow_fd, 0);
  std::string burst;
  for (int index = 0; index < kCommandCount; ++index) {
    burst += MakeEchoCommand(index);
  }
  ASSERT_TRUE(WriteAll(slow_fd, burst));
  ASSERT_TRUE(WaitUntil(
      [&] { return server_->HighWaterMarkEventCount() >= 1U; }));
  // 等待慢连接进入稳定背压暂停状态。
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // 健康连接应不受慢连接背压影响，及时收到完整响应。
  const int fast_fd = ConnectTo(server_->Port());
  ASSERT_GE(fast_fd, 0);
  const std::string expected_fast = MakeLargeReply(7, kPayloadSize);
  ASSERT_TRUE(WriteAll(fast_fd, MakeEchoCommand(7)));
  const std::string received_fast =
      ReadBytes(fast_fd, expected_fast.size());
  ASSERT_EQ(received_fast.size(), expected_fast.size());
  EXPECT_EQ(received_fast, expected_fast);

  ::close(slow_fd);
  ::close(fast_fd);
  server_->Stop();
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
}

TEST_F(TeNetProxyServerTest,
       DisconnectWhileBackpressuredCleansSessionAndInFlight) {
  TeNetProxyServerOptions options;
  options.high_water_mark = 4U * 1024U;
  options.io_threads = 2;
  constexpr std::size_t kPayloadSize = 256U * 1024U;
  constexpr int kCommandCount = 40;
  auto executed = std::make_shared<std::atomic<std::size_t>>(0);
  ASSERT_TRUE(StartServer(
      [executed, kPayloadSize] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<LargeResponseSession>(
                kPayloadSize, executed, 1));
      },
      nullptr, options));

  const int fd = ConnectTo(server_->Port(), 4 * 1024);
  ASSERT_GE(fd, 0);
  std::string burst;
  for (int index = 0; index < kCommandCount; ++index) {
    burst += MakeEchoCommand(index);
  }
  ASSERT_TRUE(WriteAll(fd, burst));
  ASSERT_TRUE(WaitUntil(
      [&] { return server_->HighWaterMarkEventCount() >= 1U; }));
  ASSERT_TRUE(WaitUntil(
      [&] { return server_->ActiveSessionCount() == 1U; }));
  ASSERT_TRUE(WaitUntil(
      [&] { return server_->InFlightTaskCount() == 0U; }));
  // 确认对端骤断发生在背压暂停期间，而非全部命令执行完毕之后。
  EXPECT_LT(executed->load(std::memory_order_relaxed),
            static_cast<std::size_t>(kCommandCount));

  // 背压期间对端 RST 骤断，会话与在途任务应干净回收。
  linger option{};
  option.l_onoff = 1;
  option.l_linger = 0;
  ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &option, sizeof(option));
  ::close(fd);

  ASSERT_TRUE(WaitUntil(
      [&] {
        return server_->ActiveSessionCount() == 0U &&
               server_->InFlightTaskCount() == 0U;
      },
      5000));
  server_->Stop();
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
}

TEST_F(TeNetProxyServerTest,
       StopWhileBackpressuredCompletesWithoutHang) {
  RunStopWhileBackpressured(TeNetProxyServerOptions{});
}

TEST_F(TeNetProxyServerTest,
       StopWhileBackpressuredWithIoThreadsCompletesWithoutHang) {
  TeNetProxyServerOptions options;
  options.io_threads = 2;
  RunStopWhileBackpressured(options);
}

TEST_F(TeNetProxyServerTest, StartFromFrontendLoopThreadFails) {
  server_ = std::make_unique<TeNetProxyServer>(
      frontend_loop_, backend_loop_, TeNetProxyServerOptions{},
      [] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<TestSession>(1));
      });

  raftkv::Status status = raftkv::Status::OK();
  RunOnFrontend([&] { status = server_->Start(); });
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), raftkv::Code::kInvalidArgument);
}

}  // namespace
}  // namespace raftproxy
