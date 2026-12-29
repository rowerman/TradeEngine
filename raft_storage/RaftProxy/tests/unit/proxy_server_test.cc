#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "raftkv/net/event_loop.h"
#include "raftproxy/server/client_session.h"
#include "raftproxy/server/proxy_server.h"
#include "raftproxy/server/rate_limiter.h"
#include "raftproxy/server/session_handler.h"

#if RAFTPROXY_USE_TE_CORO
#include "raftproxy/coro/executor.h"
#endif

namespace raftproxy {
namespace {

int ConnectTo(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }

  timeval timeout{};
  timeout.tv_sec = 2;
  ::setsockopt(
      fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  if (::connect(
          fd, reinterpret_cast<sockaddr*>(&address),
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
        fd, text.data() + written, text.size() - written,
        MSG_NOSIGNAL);
    if (count <= 0) {
      return false;
    }
    written += static_cast<std::size_t>(count);
  }
  return true;
}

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

class TestSession final : public SessionHandler {
 public:
  explicit TestSession(std::size_t id) : id_(id) {}

  Task<RespValue> Execute(const RespValue& command) override {
    RespValue response;
    if (command.elements.size() == 1 &&
        command.elements[0].text == "ID") {
      response.type = RespType::kBulkString;
      response.text = std::to_string(id_);
    } else {
      response.type = RespType::kSimpleString;
      response.text = "PONG";
    }
    co_return response;
  }

 private:
  std::size_t id_;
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

// ClientSession 测试用小桩：慢速执行器保证命令可被慢日志记录。
class SlowCommandExecutor final : public CommandExecutor {
 public:
  Task<RespValue> Execute(const RespValue&) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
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
  SlowCommandExecutor executor;
  FixedTimestampOracle oracle;
  StubTxnBackend backend;
  NoopLockResolver resolver;
  TxnCoordinator coordinator;

  ClientSessionDeps() : coordinator(&oracle, &backend, &resolver) {}
};

RespValue MakeCommand(std::vector<std::string> args) {
  RespValue command;
  command.type = RespType::kArray;
  command.elements.reserve(args.size());
  for (std::string& arg : args) {
    RespValue element;
    element.type = RespType::kBulkString;
    element.text = std::move(arg);
    command.elements.push_back(std::move(element));
  }
  return command;
}

class RunningProxy {
 public:
  using SessionFactory = ProxyServer::SessionFactory;

  explicit RunningProxy(TokenBucketRateLimiter* limiter,
                        ProxyServerOptions options = {},
                        SessionFactory factory = {})
      : options_(std::move(options)),
        factory_(std::move(factory)) {
    created = std::make_shared<std::atomic<std::size_t>>(0);
    rate_limiter = limiter;
  }

  bool Start() {
    loop_thread = std::thread([this] {
      raftkv::EventLoop loop;
      {
        std::lock_guard<std::mutex> lock(startup_mutex);
        loop_pointer = &loop;
        loop_created = true;
      }
      startup_cv.notify_all();

      {
        std::unique_lock<std::mutex> lock(startup_mutex);
        startup_cv.wait(lock, [this] { return server_ready; });
      }
      const bool started = server->Start().ok();
      {
        std::lock_guard<std::mutex> lock(startup_mutex);
        start_finished = true;
        start_ok = started;
      }
      startup_cv.notify_all();
      if (started) {
        loop.Loop();
      }
      loop_pointer = nullptr;
    });

    raftkv::EventLoop* loop = nullptr;
    {
      std::unique_lock<std::mutex> lock(startup_mutex);
      startup_cv.wait(lock, [this] { return loop_created; });
      loop = loop_pointer;
    }

    ProxyServerOptions options = std::move(options_);
    options.listen_ip = "127.0.0.1";
    options.port = 0;
    SessionFactory factory = factory_;
    server = std::make_unique<ProxyServer>(
        loop, std::move(options),
        [created = created, factory = std::move(factory)] {
          if (factory) {
            return factory();
          }
          const std::size_t id =
              created->fetch_add(1, std::memory_order_relaxed) + 1;
          return std::unique_ptr<SessionHandler>(
              std::make_unique<TestSession>(id));
        },
        rate_limiter);
    {
      std::lock_guard<std::mutex> lock(startup_mutex);
      server_ready = true;
    }
    startup_cv.notify_all();

    std::unique_lock<std::mutex> lock(startup_mutex);
    startup_cv.wait(lock, [this] { return start_finished; });
    return start_ok;
  }

  void Stop() {
    if (stopped) {
      return;
    }
    stopped = true;
    server->RequestStop();
    if (loop_thread.joinable()) {
      loop_thread.join();
    }
  }

  uint16_t Port() const { return server->Port(); }
  std::size_t Created() const {
    return created->load(std::memory_order_relaxed);
  }
  ProxyServer* Server() const { return server.get(); }

  ~RunningProxy() { Stop(); }

 private:
  ProxyServerOptions options_;
  SessionFactory factory_;
  std::shared_ptr<std::atomic<std::size_t>> created;
  TokenBucketRateLimiter* rate_limiter;
  std::unique_ptr<ProxyServer> server;
  std::thread loop_thread;
  bool stopped = false;
  std::mutex startup_mutex;
  std::condition_variable startup_cv;
  raftkv::EventLoop* loop_pointer = nullptr;
  bool loop_created = false;
  bool server_ready = false;
  bool start_finished = false;
  bool start_ok = false;
};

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

TEST(SlowLogTest, AppliesThresholdAndBoundedRingOrder) {
  SlowLogOptions options;
  options.max_entries = 3;
  options.threshold_us = 100;
  SlowLog slow_log(options);
  EXPECT_EQ(slow_log.max_entries(), 3U);
  EXPECT_EQ(slow_log.threshold_us(), 100U);

  // 未超过阈值（含等于）不记录。
  slow_log.MaybeRecord(50, MakeCommand({"PING"}));
  slow_log.MaybeRecord(100, MakeCommand({"PING"}));
  EXPECT_EQ(slow_log.Size(), 0U);

  slow_log.MaybeRecord(101, MakeCommand({"CMD1"}));
  slow_log.MaybeRecord(200, MakeCommand({"CMD2"}));
  slow_log.MaybeRecord(300, MakeCommand({"CMD3"}));
  EXPECT_EQ(slow_log.Size(), 3U);

  // 写满后淘汰最旧条目。
  slow_log.MaybeRecord(400, MakeCommand({"CMD4"}));
  EXPECT_EQ(slow_log.Size(), 3U);

  const std::vector<SlowLogEntry> entries = slow_log.Get();
  ASSERT_EQ(entries.size(), 3U);
  EXPECT_EQ(entries[0].args[0], "CMD4");
  EXPECT_EQ(entries[0].duration_us, 400U);
  EXPECT_EQ(entries[1].args[0], "CMD3");
  EXPECT_EQ(entries[1].duration_us, 300U);
  EXPECT_EQ(entries[2].args[0], "CMD2");
  EXPECT_EQ(entries[2].duration_us, 200U);
  EXPECT_GT(entries[0].id, entries[1].id);
  EXPECT_GT(entries[1].id, entries[2].id);

  const std::vector<SlowLogEntry> latest = slow_log.Get(2);
  ASSERT_EQ(latest.size(), 2U);
  EXPECT_EQ(latest[0].args[0], "CMD4");
  EXPECT_EQ(latest[1].args[0], "CMD3");
  EXPECT_EQ(slow_log.Get(10).size(), 3U);
}

TEST(SlowLogTest, TruncatesArgumentCountAndLength) {
  SlowLogOptions options;
  options.max_entries = 2;
  options.threshold_us = 0;
  SlowLog slow_log(options);

  std::vector<std::string> args;
  args.push_back("BIG");
  args.push_back(std::string(300, 'x'));
  for (int index = 0; index < 40; ++index) {
    args.push_back("arg" + std::to_string(index));
  }
  slow_log.MaybeRecord(1, MakeCommand(std::move(args)));

  const std::vector<SlowLogEntry> entries = slow_log.Get();
  ASSERT_EQ(entries.size(), 1U);
  ASSERT_EQ(entries[0].args.size(), 32U);
  EXPECT_EQ(entries[0].args[0], "BIG");
  EXPECT_EQ(entries[0].args[1].size(), 128U);
  EXPECT_EQ(entries[0].args[1], std::string(128, 'x'));
}

TEST(SlowLogTest, FormatsGetResponseAndHandlesCommands) {
  SlowLogOptions options;
  options.max_entries = 4;
  options.threshold_us = 0;
  SlowLog slow_log(options);
  slow_log.MaybeRecord(1500000, MakeCommand({"SET", "k", "v"}));
  slow_log.MaybeRecord(2500000, MakeCommand({"GET", "k"}));

  const std::vector<SlowLogEntry> entries = slow_log.Get();
  ASSERT_EQ(entries.size(), 2U);
  EXPECT_EQ(entries[0].args[0], "GET");
  EXPECT_EQ(entries[1].args[0], "SET");

  const RespValue response = slow_log.FormatGetResponse();
  ASSERT_EQ(response.type, RespType::kArray);
  ASSERT_EQ(response.elements.size(), 2U);
  const RespValue& newest = response.elements[0];
  ASSERT_EQ(newest.type, RespType::kArray);
  ASSERT_EQ(newest.elements.size(), 4U);
  EXPECT_EQ(newest.elements[0].type, RespType::kInteger);
  EXPECT_EQ(newest.elements[0].integer,
            static_cast<std::int64_t>(entries[0].id));
  EXPECT_EQ(newest.elements[1].integer, entries[0].timestamp_us / 1000000);
  EXPECT_EQ(newest.elements[2].integer, 2500000);
  ASSERT_EQ(newest.elements[3].type, RespType::kArray);
  ASSERT_EQ(newest.elements[3].elements.size(), 2U);
  EXPECT_EQ(newest.elements[3].elements[0].text, "GET");
  EXPECT_EQ(newest.elements[3].elements[1].text, "k");

  const auto get_all =
      slow_log.TryHandleSlowLogCommand(MakeCommand({"slowlog", "get"}));
  ASSERT_TRUE(get_all.has_value());
  EXPECT_EQ(get_all->type, RespType::kArray);
  EXPECT_EQ(get_all->elements.size(), 2U);

  const auto get_one = slow_log.TryHandleSlowLogCommand(
      MakeCommand({"SLOWLOG", "GeT", "1"}));
  ASSERT_TRUE(get_one.has_value());
  ASSERT_EQ(get_one->type, RespType::kArray);
  ASSERT_EQ(get_one->elements.size(), 1U);
  EXPECT_EQ(get_one->elements[0].elements[2].integer, 2500000);

  const auto get_zero = slow_log.TryHandleSlowLogCommand(
      MakeCommand({"SLOWLOG", "GET", "0"}));
  ASSERT_TRUE(get_zero.has_value());
  EXPECT_EQ(get_zero->type, RespType::kArray);
  EXPECT_EQ(get_zero->elements.size(), 2U);

  const auto len =
      slow_log.TryHandleSlowLogCommand(MakeCommand({"SlowLog", "LEN"}));
  ASSERT_TRUE(len.has_value());
  EXPECT_EQ(len->type, RespType::kInteger);
  EXPECT_EQ(len->integer, 2);

  EXPECT_FALSE(
      slow_log.TryHandleSlowLogCommand(MakeCommand({"PING"})).has_value());
  EXPECT_FALSE(
      slow_log.TryHandleSlowLogCommand(MakeCommand({})).has_value());

  const std::vector<std::vector<std::string>> invalid_commands = {
      {"SLOWLOG"},
      {"SLOWLOG", "GET", "-1"},
      {"SLOWLOG", "GET", "abc"},
      {"SLOWLOG", "GET", "1", "2"},
      {"SLOWLOG", "LEN", "1"},
      {"SLOWLOG", "RESET", "1"},
      {"SLOWLOG", "UNKNOWN"},
  };
  for (const std::vector<std::string>& args : invalid_commands) {
    const auto reply = slow_log.TryHandleSlowLogCommand(MakeCommand(args));
    ASSERT_TRUE(reply.has_value());
    EXPECT_EQ(reply->type, RespType::kError);
    EXPECT_EQ(reply->text.substr(0, 3), "ERR");
  }

  const auto reset =
      slow_log.TryHandleSlowLogCommand(MakeCommand({"SLOWLOG", "RESET"}));
  ASSERT_TRUE(reset.has_value());
  EXPECT_EQ(reset->type, RespType::kSimpleString);
  EXPECT_EQ(reset->text, "OK");
  EXPECT_EQ(slow_log.Size(), 0U);
}

TEST(SlowLogTest, RejectsOverflowAndNonStringArguments) {
  SlowLogOptions options;
  options.max_entries = 4;
  options.threshold_us = 0;
  SlowLog slow_log(options);

  const auto overflow = slow_log.TryHandleSlowLogCommand(
      MakeCommand({"SLOWLOG", "GET", "18446744073709551616"}));
  ASSERT_TRUE(overflow.has_value());
  EXPECT_EQ(overflow->type, RespType::kError);
  EXPECT_EQ(overflow->text.substr(0, 3), "ERR");

  RespValue non_string_subcommand;
  non_string_subcommand.type = RespType::kArray;
  RespValue name;
  name.type = RespType::kBulkString;
  name.text = "SLOWLOG";
  non_string_subcommand.elements.push_back(name);
  RespValue integer_arg;
  integer_arg.type = RespType::kInteger;
  integer_arg.integer = 1;
  non_string_subcommand.elements.push_back(integer_arg);
  const auto bad_sub =
      slow_log.TryHandleSlowLogCommand(non_string_subcommand);
  ASSERT_TRUE(bad_sub.has_value());
  EXPECT_EQ(bad_sub->type, RespType::kError);
  EXPECT_EQ(bad_sub->text.substr(0, 3), "ERR");

  RespValue non_string_limit;
  non_string_limit.type = RespType::kArray;
  non_string_limit.elements.push_back(name);
  RespValue get_arg;
  get_arg.type = RespType::kBulkString;
  get_arg.text = "GET";
  non_string_limit.elements.push_back(get_arg);
  non_string_limit.elements.push_back(integer_arg);
  const auto bad_limit =
      slow_log.TryHandleSlowLogCommand(non_string_limit);
  ASSERT_TRUE(bad_limit.has_value());
  EXPECT_EQ(bad_limit->type, RespType::kError);
  EXPECT_EQ(bad_limit->text.substr(0, 3), "ERR");
}

TEST(SlowLogTest, DisablesRecordingWhenMaxEntriesIsZero) {
  SlowLogOptions options;
  options.max_entries = 0;
  options.threshold_us = 0;
  SlowLog slow_log(options);
  EXPECT_EQ(slow_log.max_entries(), 0U);
  slow_log.MaybeRecord(100, MakeCommand({"SET", "k", "v"}));
  EXPECT_EQ(slow_log.Size(), 0U);
  EXPECT_TRUE(slow_log.Get().empty());
}

TEST(SlowLogTest, RedactsAuthCredentialsAndClearsOnReset) {
  SlowLogOptions options;
  options.max_entries = 2;
  options.threshold_us = 0;
  SlowLog slow_log(options);
  slow_log.MaybeRecord(1, MakeCommand({"auth", "secret"}));
  slow_log.MaybeRecord(1, MakeCommand({"AUTH", "user", "secret"}));

  const std::vector<SlowLogEntry> entries = slow_log.Get();
  ASSERT_EQ(entries.size(), 2U);
  EXPECT_EQ(entries[0].args[0], "AUTH");
  ASSERT_EQ(entries[0].args.size(), 3U);
  EXPECT_EQ(entries[0].args[1], "***");
  EXPECT_EQ(entries[0].args[2], "***");
  EXPECT_EQ(entries[1].args[0], "auth");
  ASSERT_EQ(entries[1].args.size(), 2U);
  EXPECT_EQ(entries[1].args[1], "***");

  slow_log.Reset();
  EXPECT_EQ(slow_log.Size(), 0U);
  EXPECT_TRUE(slow_log.Get().empty());
}

TEST(ProxyServerTest, KeepsPipelineResponsesOrderedAndAppliesRateLimit) {
  TokenBucketRateLimiter limiter(2, 0.0);
  RunningProxy proxy(&limiter);
  ASSERT_TRUE(proxy.Start());

  const int fd = ConnectTo(proxy.Port());
  ASSERT_GE(fd, 0);
  const std::string pipeline =
      "*1\r\n$4\r\nPING\r\n"
      "*1\r\n$4\r\nPING\r\n"
      "*1\r\n$4\r\nPING\r\n";
  ASSERT_TRUE(WriteAll(fd, pipeline));
  const std::string expected =
      "+PONG\r\n+PONG\r\n-ERR rate limit exceeded\r\n";
  EXPECT_EQ(ReadBytes(fd, expected.size()), expected);
  ::close(fd);
  proxy.Stop();
}

TEST(ProxyServerTest, CreatesIndependentSessionPerConnection) {
  TokenBucketRateLimiter limiter(100, 0.0);
  RunningProxy proxy(&limiter);
  ASSERT_TRUE(proxy.Start());

  const int first = ConnectTo(proxy.Port());
  const int second = ConnectTo(proxy.Port());
  ASSERT_GE(first, 0);
  ASSERT_GE(second, 0);
  const std::string command = "*1\r\n$2\r\nID\r\n";
  ASSERT_TRUE(WriteAll(first, command));
  ASSERT_TRUE(WriteAll(second, command));
  const std::string first_expected = "$1\r\n1\r\n";
  const std::string second_expected = "$1\r\n2\r\n";
  EXPECT_EQ(
      ReadBytes(first, first_expected.size()), first_expected);
  EXPECT_EQ(
      ReadBytes(second, second_expected.size()), second_expected);
  EXPECT_EQ(proxy.Created(), 2U);
  ::close(first);
  ::close(second);
  proxy.Stop();
}

TEST(ProxyServerTest, ReportsClientSummariesAndStats) {
  TokenBucketRateLimiter limiter(100, 0.0);
  RunningProxy proxy(&limiter);
  ASSERT_TRUE(proxy.Start());
  ProxyServer* server = proxy.Server();

  const std::string command = "*1\r\n$2\r\nID\r\n";
  const int first = ConnectTo(proxy.Port());
  ASSERT_GE(first, 0);
  ASSERT_TRUE(WriteAll(first, command + command));
  const std::string first_expected =
      "$1\r\n1\r\n$1\r\n1\r\n";
  EXPECT_EQ(
      ReadBytes(first, first_expected.size()), first_expected);

  const int second = ConnectTo(proxy.Port());
  ASSERT_GE(second, 0);
  ASSERT_TRUE(WriteAll(second, command));
  const std::string second_expected = "$1\r\n2\r\n";
  EXPECT_EQ(
      ReadBytes(second, second_expected.size()), second_expected);

  const std::vector<ClientSessionSummary> summaries =
      server->GetClientSummaries();
  ASSERT_EQ(summaries.size(), 2U);
  EXPECT_LT(summaries[0].id, summaries[1].id);
  EXPECT_EQ(summaries[0].id, 1U);
  EXPECT_EQ(summaries[1].id, 2U);
  EXPECT_FALSE(summaries[0].name.empty());
  EXPECT_FALSE(summaries[1].name.empty());
  EXPECT_EQ(summaries[0].commands_processed, 2U);
  EXPECT_EQ(summaries[1].commands_processed, 1U);

  std::string expected_client_list;
  for (const ClientSessionSummary& summary : summaries) {
    expected_client_list +=
        "id=" + std::to_string(summary.id) +
        " name=" + summary.name +
        " cmds=" + std::to_string(summary.commands_processed) + "\n";
  }
  EXPECT_EQ(server->FormatClientList(), expected_client_list);
  EXPECT_EQ(
      server->FormatInfo(),
      "# Server\r\nraftproxy_version:0.1.0\r\n"
      "# Clients\r\nconnected_clients:2\r\n"
      "# Stats\r\ntotal_commands_processed:3\r\n");

  ::close(first);
  ::close(second);

  // 等待服务端将断开的连接从会话表移除。
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!server->GetClientSummaries().empty() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(server->GetClientSummaries().empty());
  EXPECT_TRUE(server->FormatClientList().empty());
  EXPECT_EQ(
      server->FormatInfo(),
      "# Server\r\nraftproxy_version:0.1.0\r\n"
      "# Clients\r\nconnected_clients:0\r\n"
      "# Stats\r\ntotal_commands_processed:3\r\n");
  proxy.Stop();
}

TEST(ProxyServerTest, RejectsMalformedRespAndClosesConnection) {
  TokenBucketRateLimiter limiter(100, 0.0);
  RunningProxy proxy(&limiter);
  ASSERT_TRUE(proxy.Start());

  const int fd = ConnectTo(proxy.Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, "bad\r\n"));
  const std::string expected = "-ERR Protocol error\r\n";
  EXPECT_EQ(ReadBytes(fd, expected.size()), expected);

  char byte = 0;
  EXPECT_EQ(::recv(fd, &byte, 1, 0), 0);
  ::close(fd);
  proxy.Stop();
}

TEST(ProxyServerTest, RecordsSlowCommandsAndHandlesSlowLogCommand) {
  TokenBucketRateLimiter limiter(100, 0.0);
  ProxyServerOptions options;
  options.slowlog_options.max_entries = 8;
  options.slowlog_options.threshold_us = 0;
  RunningProxy proxy(
      &limiter, options,
      [] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<SlowSession>());
      });
  ASSERT_TRUE(proxy.Start());
  ProxyServer* server = proxy.Server();

  const int fd = ConnectTo(proxy.Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, "*1\r\n$4\r\nPING\r\n"));
  EXPECT_EQ(ReadBytes(fd, 7), "+PONG\r\n");

  const std::vector<SlowLogEntry> entries = server->GetSlowLogEntries();
  ASSERT_EQ(entries.size(), 1U);
  ASSERT_FALSE(entries[0].args.empty());
  EXPECT_EQ(entries[0].args[0], "PING");
  EXPECT_GT(entries[0].duration_us, 0U);

  // SLOWLOG 命令由代理直接拦截回包，不再进入 handler。
  ASSERT_TRUE(WriteAll(fd, "*2\r\n$7\r\nSLOWLOG\r\n$3\r\nLEN\r\n"));
  EXPECT_EQ(ReadBytes(fd, 4), ":1\r\n");
  EXPECT_EQ(server->GetSlowLogEntries().size(), 1U);

  ::close(fd);
  proxy.Stop();
}

TEST(ProxyServerTest, ClientSessionAuthAndMultiGuardSlowLog) {
  TokenBucketRateLimiter limiter(100, 0.0);
  ProxyServerOptions options;
  options.slowlog_options.max_entries = 8;
  options.slowlog_options.threshold_us = 0;
  auto deps = std::make_shared<ClientSessionDeps>();
  RunningProxy proxy(
      &limiter, options,
      [deps] {
        auto session = std::make_unique<ClientSession>(
            &deps->executor, &deps->oracle, &deps->backend,
            &deps->resolver, &deps->coordinator);
        session->SetAuthToken("secret");
        return std::unique_ptr<SessionHandler>(std::move(session));
      });
  ASSERT_TRUE(proxy.Start());
  ProxyServer* server = proxy.Server();

  const int fd = ConnectTo(proxy.Port());
  ASSERT_GE(fd, 0);

  // PING 允许未认证明文执行，并产生一条慢日志。
  ASSERT_TRUE(WriteAll(fd, "*1\r\n$4\r\nPING\r\n"));
  EXPECT_EQ(ReadBytes(fd, 7), "+PONG\r\n");
  ASSERT_TRUE(WaitUntil(
      [&] { return server->GetSlowLogEntries().size() == 1U; }));

  const std::string no_auth = "-NOAUTH Authentication required.\r\n";
  ASSERT_TRUE(WriteAll(
      fd, "*2\r\n$7\r\nSLOWLOG\r\n$3\r\nGET\r\n"));
  EXPECT_EQ(ReadBytes(fd, no_auth.size()), no_auth);
  ASSERT_TRUE(WriteAll(
      fd, "*2\r\n$7\r\nSLOWLOG\r\n$5\r\nRESET\r\n"));
  EXPECT_EQ(ReadBytes(fd, no_auth.size()), no_auth);
  // 未认证的 SLOWLOG RESET 不得清空既有慢日志。
  const std::vector<SlowLogEntry> after_unauth =
      server->GetSlowLogEntries();
  EXPECT_FALSE(after_unauth.empty());
  EXPECT_TRUE(WaitUntil([&] {
    for (const SlowLogEntry& entry : server->GetSlowLogEntries()) {
      if (!entry.args.empty() && entry.args[0] == "PING") {
        return true;
      }
    }
    return false;
  }));

  ASSERT_TRUE(WriteAll(fd, "*2\r\n$4\r\nAUTH\r\n$6\r\nsecret\r\n"));
  EXPECT_EQ(ReadBytes(fd, 5), "+OK\r\n");
  ASSERT_TRUE(WriteAll(fd, "*1\r\n$5\r\nMULTI\r\n"));
  EXPECT_EQ(ReadBytes(fd, 5), "+OK\r\n");

  // MULTI 事务态下 SLOWLOG 交给 handler 拒绝并标记 dirty。
  ASSERT_TRUE(WriteAll(
      fd, "*2\r\n$7\r\nSLOWLOG\r\n$3\r\nGET\r\n"));
  const std::string rejected =
      "-ERR command 'SLOWLOG' is not allowed or has invalid arity in MULTI\r\n";
  EXPECT_EQ(ReadBytes(fd, rejected.size()), rejected);
  ASSERT_TRUE(WriteAll(fd, "*1\r\n$4\r\nEXEC\r\n"));
  const std::string aborted =
      "-EXECABORT Transaction discarded because of previous errors\r\n";
  EXPECT_EQ(ReadBytes(fd, aborted.size()), aborted);

  ::close(fd);
  proxy.Stop();
}

TEST(ProxyServerTest, RejectsConnectionsOverMaxConnections) {
  TokenBucketRateLimiter limiter(100, 0.0);
  ProxyServerOptions options;
  options.max_connections = 2;
  RunningProxy proxy(&limiter, options);
  ASSERT_TRUE(proxy.Start());
  ProxyServer* server = proxy.Server();

  const int first = ConnectTo(proxy.Port());
  const int second = ConnectTo(proxy.Port());
  ASSERT_GE(first, 0);
  ASSERT_GE(second, 0);
  ASSERT_TRUE(WaitUntil(
      [&] { return server->GetClientSummaries().size() == 2U; }));

  const int rejected = ConnectTo(proxy.Port());
  ASSERT_GE(rejected, 0);
  EXPECT_TRUE(WaitUntil(
      [&] { return server->RejectedConnectionCount() == 1U; }));
  EXPECT_EQ(server->RejectedConnectionCount(), 1U);
  EXPECT_EQ(server->GetClientSummaries().size(), 2U);

  char byte = 0;
  EXPECT_LE(::recv(rejected, &byte, 1, 0), 0);
  ::close(rejected);

  // 已接纳连接仍可正常服务。
  ASSERT_TRUE(WriteAll(first, "*1\r\n$4\r\nPING\r\n"));
  EXPECT_EQ(ReadBytes(first, 7), "+PONG\r\n");

  ::close(first);
  ::close(second);
  proxy.Stop();
}

TEST(ProxyServerTest, KicksIdleConnectionsOnTimeout) {
  TokenBucketRateLimiter limiter(100, 0.0);
  ProxyServerOptions options;
  options.idle_timeout_ms = 100;
  RunningProxy proxy(&limiter, options);
  ASSERT_TRUE(proxy.Start());
  ProxyServer* server = proxy.Server();

  const int fd = ConnectTo(proxy.Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WaitUntil(
      [&] { return server->GetClientSummaries().size() == 1U; }));

  char byte = 0;
  EXPECT_EQ(::recv(fd, &byte, 1, 0), 0);
  EXPECT_TRUE(WaitUntil(
      [&] { return server->GetClientSummaries().empty(); }));

  ::close(fd);
  proxy.Stop();
}

#if RAFTPROXY_USE_TE_CORO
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

TEST(ProxyServerTest, WaitsForInFlightCommandBeforeStopping) {
  auto entered = std::make_shared<std::atomic<bool>>(false);
  auto finished = std::make_shared<std::atomic<bool>>(false);
  auto loop_exited = std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<AsyncEvent> gate;

  std::mutex startup_mutex;
  std::condition_variable startup_cv;
  raftkv::EventLoop* loop_ptr = nullptr;
  std::unique_ptr<ProxyServer> server;
  bool loop_created = false;
  bool server_ready = false;
  bool start_finished = false;
  bool start_ok = false;

  std::thread loop_thread([&] {
    raftkv::EventLoop loop;
    gate = std::make_shared<AsyncEvent>(&loop);
    {
      std::lock_guard<std::mutex> lock(startup_mutex);
      loop_ptr = &loop;
      loop_created = true;
    }
    startup_cv.notify_all();

    {
      std::unique_lock<std::mutex> lock(startup_mutex);
      startup_cv.wait(lock, [&] { return server_ready; });
    }
    const bool ok = server->Start().ok();
    {
      std::lock_guard<std::mutex> lock(startup_mutex);
      start_finished = true;
      start_ok = ok;
    }
    startup_cv.notify_all();
    if (ok) {
      loop.Loop();
    }
    loop_exited->store(true, std::memory_order_release);
  });

  {
    std::unique_lock<std::mutex> lock(startup_mutex);
    startup_cv.wait(lock, [&] { return loop_created; });
  }

  ProxyServerOptions options;
  options.listen_ip = "127.0.0.1";
  options.port = 0;
  server = std::make_unique<ProxyServer>(
      loop_ptr, std::move(options),
      [gate, entered, finished] {
        return std::unique_ptr<SessionHandler>(
            std::make_unique<SuspendedSession>(gate, entered, finished));
      });
  {
    std::lock_guard<std::mutex> lock(startup_mutex);
    server_ready = true;
  }
  startup_cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(startup_mutex);
    startup_cv.wait(lock, [&] { return start_finished; });
  }
  ASSERT_TRUE(start_ok);

  const int fd = ConnectTo(server->Port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAll(fd, "*1\r\n$4\r\nWAIT\r\n"));

  while (!entered->load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  // Request stop while the command coroutine is suspended inside AsyncScope.
  server->RequestStop();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(loop_exited->load(std::memory_order_acquire));
  EXPECT_FALSE(finished->load(std::memory_order_acquire));

  // Unblocking the in-flight command allows AsyncScope::Join() to complete.
  gate->Notify();
  loop_thread.join();

  EXPECT_TRUE(finished->load(std::memory_order_acquire));
  EXPECT_TRUE(loop_exited->load(std::memory_order_acquire));
  ::close(fd);
  server.reset();
}
#endif

}  // namespace
}  // namespace raftproxy
