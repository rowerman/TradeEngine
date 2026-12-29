#include "raftproxy/admin/admin_endpoints.h"

#if RAFTPROXY_ENABLE_ADMIN_HTTP

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "pd.pb.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/kv_methods.h"
#include "raftkv/rpc/rpc_server.h"
#include "raftpd/common/pd_methods.h"
#include "raftproxy/admin/admin_http_server.h"
#include "raftproxy/coro/executor.h"
#include "raftproxy/route/pd_client.h"
#include "raftproxy/route/region_cache.h"
#include "raftproxy/storage_client/kv_backend_client.h"
#include "raftproxy/txn/lock_resolver.h"
#include "raftproxy/txn/mvcc_codec.h"
#include "rpc_kv.pb.h"

namespace raftproxy {
namespace {

int ConnectTo(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  timeval timeout{};
  timeout.tv_sec = 2;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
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

bool WriteAll(int fd, std::string_view data) {
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t count = ::send(fd, data.data() + written,
                                 data.size() - written, MSG_NOSIGNAL);
    if (count <= 0) {
      return false;
    }
    written += static_cast<std::size_t>(count);
  }
  return true;
}

struct RawResponse {
  int status = -1;
  std::string status_message;
  std::string status_line;
  std::map<std::string, std::string> headers;
  std::string body;
};

std::string Trim(std::string value) {
  std::size_t begin = 0;
  while (begin < value.size() &&
         (value[begin] == ' ' || value[begin] == '\t')) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

std::string LowerAscii(std::string value) {
  for (char& c : value) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return value;
}

class HttpClient {
 public:
  explicit HttpClient(std::uint16_t port) : fd_(ConnectTo(port)) {}
  ~HttpClient() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;

  bool valid() const { return fd_ >= 0; }

  bool Send(std::string_view data) {
    return fd_ >= 0 && WriteAll(fd_, data);
  }

  RawResponse ReadResponse() {
    RawResponse response;
    std::size_t header_end = std::string::npos;
    while (true) {
      header_end = buffer_.find("\r\n\r\n");
      if (header_end != std::string::npos) {
        break;
      }
      if (!Fill()) {
        return response;
      }
    }

    const std::string head = buffer_.substr(0, header_end);
    buffer_.erase(0, header_end + 4);

    const std::size_t first_line_end = head.find("\r\n");
    const std::string status_line =
        first_line_end == std::string::npos ? head
                                            : head.substr(0, first_line_end);
    response.status_line = status_line;
    const std::size_t space1 = status_line.find(' ');
    if (space1 != std::string::npos) {
      const std::size_t space2 = status_line.find(' ', space1 + 1);
      const std::string code =
          status_line.substr(space1 + 1,
                             space2 == std::string::npos ? std::string::npos
                                                         : space2 - space1 - 1);
      try {
        response.status = std::stoi(code);
      } catch (...) {
        response.status = -1;
      }
      if (space2 != std::string::npos) {
        response.status_message = status_line.substr(space2 + 1);
      }
    }

    std::size_t pos = first_line_end == std::string::npos
                          ? head.size()
                          : first_line_end + 2;
    while (pos < head.size()) {
      const std::size_t line_end = head.find("\r\n", pos);
      const std::string line =
          head.substr(pos, line_end == std::string::npos ? std::string::npos
                                                          : line_end - pos);
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        response.headers[LowerAscii(Trim(line.substr(0, colon)))] =
            Trim(line.substr(colon + 1));
      }
      if (line_end == std::string::npos) {
        break;
      }
      pos = line_end + 2;
    }

    std::size_t content_length = 0;
    const auto length_it = response.headers.find("content-length");
    if (length_it != response.headers.end()) {
      try {
        content_length =
            static_cast<std::size_t>(std::stoull(length_it->second));
      } catch (...) {
        content_length = 0;
      }
    }
    while (buffer_.size() < content_length) {
      if (!Fill()) {
        break;
      }
    }
    response.body = buffer_.substr(0, content_length);
    if (buffer_.size() >= content_length) {
      buffer_.erase(0, content_length);
    }
    return response;
  }

 private:
  bool Fill() {
    char data[4096];
    const ssize_t count = ::recv(fd_, data, sizeof(data), 0);
    if (count <= 0) {
      return false;
    }
    buffer_.append(data, static_cast<std::size_t>(count));
    return true;
  }

  int fd_ = -1;
  std::string buffer_;
};

RawResponse SendRequest(std::uint16_t port, std::string_view method,
                        std::string_view target) {
  HttpClient client(port);
  if (!client.valid()) {
    return {};
  }
  std::string request;
  request.reserve(method.size() + target.size() + 64);
  request += method;
  request += ' ';
  request += target;
  request += " HTTP/1.1\r\nHost: localhost\r\n";
  if (method == "POST" || method == "PUT") {
    request += "Content-Length: 0\r\n";
  }
  request += "\r\n";
  if (!client.Send(request)) {
    return {};
  }
  return client.ReadResponse();
}

bool HasJsonContentType(const RawResponse& response) {
  const auto it = response.headers.find("content-type");
  return it != response.headers.end() &&
         it->second.find("application/json") != std::string::npos;
}

std::size_t CountOccurrences(std::string_view text, std::string_view needle) {
  std::size_t count = 0;
  std::size_t pos = 0;
  while ((pos = text.find(needle, pos)) != std::string_view::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

std::string Endpoint(std::uint16_t port) {
  return "127.0.0.1:" + std::to_string(port);
}

PdClientOptions MakePdOptions(std::string endpoint) {
  PdClientOptions options;
  options.endpoint = std::move(endpoint);
  options.rpc_timeout_ms = 1000;
  options.retry_interval_ms = 2;
  options.max_attempts = 100;
  options.max_redirects = 2;
  return options;
}

KvBackendClientOptions MakeKvOptions() {
  KvBackendClientOptions options;
  options.rpc_timeout_ms = 1000;
  options.max_attempts = 2;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 2;
  options.circuit_breaker.failure_threshold = 2;
  options.circuit_breaker.open_duration_ms = 50;
  options.circuit_breaker.half_open_max_calls = 1;
  return options;
}

struct MockState {
  std::string kv_address;
  std::uint64_t region_id = 1;
  std::string start_key;
  std::string end_key = "z";
  std::uint64_t epoch_conf_ver = 0;
  std::uint64_t epoch_version = 1;
  std::uint64_t leader_peer_id = 7;
  std::uint64_t leader_store_id = 9;
  std::string leader_address;
  bool increment_epoch = false;
  std::uint64_t tso_physical_ms = 123;
  std::uint64_t tso_logical = 7;
  std::atomic<std::uint64_t> tso_request_count{0};
  std::atomic<std::uint64_t> region_request_count{0};
  std::atomic<std::uint64_t> get_request_count{0};
};

raftkv::Status RegisterPdHandlers(raftkv::RpcServer* server,
                                  std::shared_ptr<MockState> state) {
  raftkv::Status status = server->RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [state](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
        state->region_request_count.fetch_add(1, std::memory_order_relaxed);
        raftpd::proto::GetRegionResponse response;
        auto* region = response.mutable_region();
        region->set_id(state->region_id);
        region->set_start_key(state->start_key);
        region->set_end_key(state->end_key);
        region->mutable_epoch()->set_conf_ver(state->epoch_conf_ver);
        region->mutable_epoch()->set_version(state->epoch_version);
        response.mutable_leader()->set_id(state->leader_peer_id);
        response.mutable_leader()->set_store_id(state->leader_store_id);
        response.mutable_leader_store()->set_id(state->leader_store_id);
        response.mutable_leader_store()->set_address(
            state->leader_address.empty() ? state->kv_address
                                          : state->leader_address);
        if (state->increment_epoch) {
          state->epoch_version += 1;
        }
        done(raftkv::Status::OK(), &response);
      });
  if (!status.ok()) {
    return status;
  }
  return server->RegisterMethod(
      raftpd::kPdGetTsoRpcMethod,
      [state](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
        state->tso_request_count.fetch_add(1, std::memory_order_relaxed);
        auto response = std::make_shared<raftpd::proto::TsoResponse>();
        response->set_physical_ms(state->tso_physical_ms);
        response->set_logical(state->tso_logical);
        response->set_count(1);
        done(raftkv::Status::OK(), response.get());
      });
}

raftkv::Status RegisterKvHandler(raftkv::RpcServer* server,
                                 std::shared_ptr<MockState> state) {
  return server->RegisterMethod(
      raftkv::kKvGetRpcMethod,
      [state](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvGetRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument("invalid get request"),
               nullptr);
          return;
        }
        state->get_request_count.fetch_add(1, std::memory_order_relaxed);
        raftkv::proto::KvGetResponse response;
        response.set_status(raftkv::proto::STATUS_CODE_OK);
        response.set_value("value");
        done(raftkv::Status::OK(), &response);
      });
}

class NullLockBackend final : public LockResolverBackend {
 public:
  Task<StatusOr<KvResponse>> Get(std::string_view,
                                 std::string_view) override {
    co_return StatusOr<KvResponse>(KvResponse{});
  }
  Task<StatusOr<KvScanResult>> Scan(std::string_view, std::string_view,
                                    std::string_view, std::size_t) override {
    co_return StatusOr<KvScanResult>(KvScanResult{});
  }
  Task<raftkv::Status> AtomicBatch(std::string_view,
                                   std::vector<KvWriteEntry>,
                                   std::vector<KvCondition>) override {
    co_return raftkv::Status::OK();
  }
};

class TestEnvironment {
 public:
  TestEnvironment() : state_(std::make_shared<MockState>()) {
    pd_server_ =
        std::make_unique<raftkv::RpcServer>(&loop_, "admin-endpoints-pd", 0);
    kv_server_ =
        std::make_unique<raftkv::RpcServer>(&loop_, "admin-endpoints-kv", 0);
    if (!RegisterPdHandlers(pd_server_.get(), state_).ok() ||
        !RegisterKvHandler(kv_server_.get(), state_).ok()) {
      throw std::runtime_error("mock rpc register failed");
    }
    if (!pd_server_->Start().ok() || !kv_server_->Start().ok()) {
      throw std::runtime_error("mock rpc start failed");
    }
    state_->kv_address = Endpoint(kv_server_->Port());
    pd_client_ = std::make_unique<PdClient>(
        &loop_, MakePdOptions(Endpoint(pd_server_->Port())));
    cache_ = std::make_unique<RegionCache>(&loop_, pd_client_.get());
    kv_client_ = std::make_unique<KvBackendClient>(
        &loop_, cache_.get(), MakeKvOptions());
    tso_client_ = std::make_unique<TsoClient>(
        &loop_, MakePdOptions(Endpoint(pd_server_->Port())));
    resolver_ = std::make_unique<LockResolver>(&lock_backend_);
  }

  raftkv::EventLoop* loop() { return &loop_; }
  MockState& state() { return *state_; }
  std::uint16_t kv_port() const { return kv_server_->Port(); }
  const KvBackendClient* kv_client() const { return kv_client_.get(); }
  const RegionCache* region_cache() const { return cache_.get(); }
  const LockResolver* lock_resolver() const { return resolver_.get(); }
  const TsoClient* tso_client() const { return tso_client_.get(); }

  TsoClient* mutable_tso_client() { return tso_client_.get(); }
  RegionCache* mutable_region_cache() { return cache_.get(); }
  KvBackendClient* mutable_kv_client() { return kv_client_.get(); }
  LockResolver* mutable_lock_resolver() { return resolver_.get(); }

 private:
  raftkv::EventLoop loop_;
  std::shared_ptr<MockState> state_;
  std::unique_ptr<raftkv::RpcServer> pd_server_;
  std::unique_ptr<raftkv::RpcServer> kv_server_;
  std::unique_ptr<PdClient> pd_client_;
  std::unique_ptr<RegionCache> cache_;
  std::unique_ptr<KvBackendClient> kv_client_;
  std::unique_ptr<TsoClient> tso_client_;
  NullLockBackend lock_backend_;
  std::unique_ptr<LockResolver> resolver_;
};

template <typename T>
Task<T> RunAndQuit(raftkv::EventLoop* loop, Task<T> task) {
  try {
    T value = co_await std::move(task);
    loop->Quit();
    co_return value;
  } catch (...) {
    loop->Quit();
    throw;
  }
}

template <typename T>
T RunTaskOnLoop(raftkv::EventLoop* loop, Task<T> task,
                std::uint64_t timeout_ms = 3000) {
  auto driver = DriveTask(RunAndQuit(loop, std::move(task)));
  bool timed_out = false;
  const auto timer_id = loop->RunAfter(timeout_ms, [&] {
    timed_out = true;
    loop->Quit();
  });
  loop->QueueInLoop([&driver] { driver.Resume(); });
  loop->Loop();
  loop->CancelTimer(timer_id);
  if (timed_out) {
    throw std::runtime_error("coroutine timed out on event loop");
  }
  return std::move(driver).Result();
}

Task<bool> PopulateThreeRegions(TestEnvironment* env) {
  MockState& state = env->state();
  bool ok = true;
  state.region_id = 1;
  state.start_key.clear();
  state.end_key = "m";
  state.epoch_conf_ver = 1;
  state.epoch_version = 2;
  ok = ok && (co_await env->mutable_region_cache()->LocateKey("a")).ok();
  state.region_id = 2;
  state.start_key = "m";
  state.end_key = "z";
  state.epoch_conf_ver = 3;
  state.epoch_version = 4;
  ok = ok && (co_await env->mutable_region_cache()->LocateKey("n")).ok();
  state.region_id = 3;
  state.start_key = "z";
  state.end_key.clear();
  state.epoch_conf_ver = 5;
  state.epoch_version = 6;
  ok = ok && (co_await env->mutable_region_cache()->LocateKey("zz")).ok();
  co_return ok;
}

Task<bool> LocateSingleRegion(TestEnvironment* env) {
  StatusOr<CachedRegion> located =
      co_await env->mutable_region_cache()->LocateKey("key");
  co_return located.ok();
}

Task<bool> FetchTso(TestEnvironment* env) {
  StatusOr<std::uint64_t> result =
      co_await env->mutable_tso_client()->GetTimestamp();
  co_return result.ok();
}

Task<bool> ExecuteKvGet(TestEnvironment* env) {
  StatusOr<KvResponse> result = co_await env->mutable_kv_client()->ExecuteOnKey(
      "key", KvOperation::kGet, "", true);
  co_return result.ok();
}

MvccLockRecord MakeFutureLock() {
  MvccLockRecord lock;
  lock.primary_key = "primary";
  lock.start_ts = 300;
  lock.ttl_ms = 3000;
  lock.expire_at_ms = 100000;
  return lock;
}

Task<bool> ResolveFutureLock(TestEnvironment* env) {
  const MvccLockRecord lock = MakeFutureLock();
  const raftkv::Status status =
      co_await env->mutable_lock_resolver()->Resolve("secondary", lock,
                                                     "lock", 200);
  co_return status.ok();
}

Task<bool> PrepareAllComponents(TestEnvironment* env) {
  const bool regions = co_await PopulateThreeRegions(env);
  const bool tso = co_await FetchTso(env);
  const bool kv = co_await ExecuteKvGet(env);
  const bool lock = co_await ResolveFutureLock(env);
  co_return regions && tso && kv && lock;
}

Task<bool> PrepareEscapingSources(TestEnvironment* env) {
  const bool region =
      (co_await env->mutable_region_cache()->LocateKey("m")).ok();
  const bool kv = co_await ExecuteKvGet(env);
  co_return region && kv;
}

Task<bool> LocateRegionForKey(TestEnvironment* env, std::string key) {
  StatusOr<CachedRegion> located =
      co_await env->mutable_region_cache()->LocateKey(key);
  co_return located.ok();
}

Task<bool> PrepareConcurrentSources(TestEnvironment* env) {
  const bool region = co_await LocateSingleRegion(env);
  const bool tso = co_await FetchTso(env);
  const bool kv = co_await ExecuteKvGet(env);
  const bool lock = co_await ResolveFutureLock(env);
  co_return region && tso && kv && lock;
}

AdminEndpointsSources MakeSources(const TestEnvironment& env) {
  AdminEndpointsSources sources;
  sources.kv_client = env.kv_client();
  sources.region_cache = env.region_cache();
  sources.lock_resolver = env.lock_resolver();
  sources.tso_client = env.tso_client();
  return sources;
}

AdminHttpServerOptions DefaultOptions() {
  AdminHttpServerOptions options;
  options.listen_ip = "127.0.0.1";
  options.port = 0;
  return options;
}

struct BackgroundSummary {
  bool exception = false;
  bool all_ok = true;
  std::size_t iterations = 0;
};

Task<void> RunBackgroundUpdates(TestEnvironment* env,
                                std::atomic<bool>* start_clients,
                                std::atomic<int>* remaining_clients,
                                BackgroundSummary* summary) {
  const MvccLockRecord lock = MakeFutureLock();
  try {
    if (!co_await PrepareConcurrentSources(env)) {
      summary->all_ok = false;
    }
    start_clients->store(true, std::memory_order_release);
    for (std::size_t round = 0; round < 300; ++round) {
      StatusOr<std::uint64_t> tso =
          co_await env->mutable_tso_client()->GetTimestamp();
      StatusOr<CachedRegion> region =
          co_await env->mutable_region_cache()->InvalidateAndRefresh(1, "key");
      StatusOr<KvResponse> kv = co_await env->mutable_kv_client()->ExecuteOnKey(
          "key", KvOperation::kGet, "", true);
      const raftkv::Status lock_status =
          co_await env->mutable_lock_resolver()->Resolve("secondary", lock,
                                                         "lock", 200);
      if (!tso.ok() || !region.ok() || !kv.ok() || !lock_status.ok()) {
        summary->all_ok = false;
      }
      ++summary->iterations;
      if (remaining_clients->load(std::memory_order_acquire) == 0 &&
          round >= 1) {
        break;
      }
      co_await AsyncSleep(env->loop(), 1);
    }
  } catch (...) {
    summary->exception = true;
  }
  start_clients->store(true, std::memory_order_release);
  env->loop()->Quit();
}

TEST(AdminEndpointsTest, AllEndpointsReturnSnapshotsFromRealComponents) {
  TestEnvironment env;
  ASSERT_TRUE(RunTaskOnLoop(env.loop(), PrepareAllComponents(&env)));

  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const std::string leader = Endpoint(env.kv_port());

  const RawResponse cluster =
      SendRequest(server.Port(), "GET", "/api/v1/cluster");
  EXPECT_EQ(cluster.status, 200);
  EXPECT_EQ(cluster.status_message, "OK");
  EXPECT_TRUE(HasJsonContentType(cluster));
  const std::string expected_cluster =
      "{\"stores\":[{\"address\":\"" + leader +
      "\",\"connected\":true,\"circuit_breaker\":{\"state\":\"closed\","
      "\"consecutive_failures\":0,\"half_open_in_flight\":0,"
      "\"total_successes\":1,\"total_failures\":0,\"total_rejected\":0,"
      "\"open_transitions\":0}}]}";
  EXPECT_EQ(cluster.body, expected_cluster);

  const RawResponse regions =
      SendRequest(server.Port(), "GET", "/api/v1/regions");
  EXPECT_EQ(regions.status, 200);
  EXPECT_TRUE(HasJsonContentType(regions));
  std::string expected_regions;
  expected_regions +=
      "{\"total_regions\":3,\"offset\":0,\"limit\":100,\"regions\":[";
  expected_regions +=
      "{\"region_id\":1,\"start_key\":\"\",\"start_key_hex\":\"\","
      "\"end_key\":\"m\",\"end_key_hex\":\"6d\","
      "\"epoch_conf_ver\":1,\"epoch_version\":2,\"leader_peer_id\":7,"
      "\"leader_store_id\":9,\"leader_address\":\"" +
      leader + "\"},";
  expected_regions +=
      "{\"region_id\":2,\"start_key\":\"m\",\"start_key_hex\":\"6d\","
      "\"end_key\":\"z\",\"end_key_hex\":\"7a\","
      "\"epoch_conf_ver\":3,\"epoch_version\":4,\"leader_peer_id\":7,"
      "\"leader_store_id\":9,\"leader_address\":\"" +
      leader + "\"},";
  expected_regions +=
      "{\"region_id\":3,\"start_key\":\"z\",\"start_key_hex\":\"7a\","
      "\"end_key\":\"\",\"end_key_hex\":\"\","
      "\"epoch_conf_ver\":5,\"epoch_version\":6,\"leader_peer_id\":7,"
      "\"leader_store_id\":9,\"leader_address\":\"" +
      leader + "\"}]}";
  EXPECT_EQ(regions.body, expected_regions);

  const RawResponse locks =
      SendRequest(server.Port(), "GET", "/api/v1/locks");
  EXPECT_EQ(locks.status, 200);
  EXPECT_TRUE(HasJsonContentType(locks));
  EXPECT_EQ(locks.body,
            "{\"resolve_attempts\":1,\"skipped_future_locks\":1,"
            "\"lock_conflicts\":0,\"roll_forwards\":0,\"roll_backs\":0,"
            "\"resolve_errors\":0}");

  const RawResponse tso = SendRequest(server.Port(), "GET", "/api/v1/tso");
  EXPECT_EQ(tso.status, 200);
  EXPECT_TRUE(HasJsonContentType(tso));
  const std::string expected_tso =
      std::to_string((std::uint64_t{123} << 18U) | 7U);
  EXPECT_NE(tso.body.find("\"valid\":true"), std::string::npos);
  EXPECT_NE(tso.body.find("\"last_tso\":" + expected_tso),
            std::string::npos);
  EXPECT_NE(tso.body.find("\"last_latency_us\":"), std::string::npos);
  EXPECT_NE(tso.body.find("\"updated_at_unix_ms\":"), std::string::npos);
  EXPECT_NE(tso.body.find("\"fetch_successes\":1"), std::string::npos);
  EXPECT_NE(tso.body.find("\"fetch_failures\":0"), std::string::npos);

  server.Stop();
}

TEST(AdminEndpointsTest, RegionsPaginationAndStrictQueryParsing) {
  TestEnvironment env;
  ASSERT_TRUE(RunTaskOnLoop(env.loop(), PopulateThreeRegions(&env)));

  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  const std::uint16_t port = server.Port();

  RawResponse response =
      SendRequest(port, "GET", "/api/v1/regions?offset=1&limit=1");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"total_regions\":3"), std::string::npos);
  EXPECT_NE(response.body.find("\"offset\":1,\"limit\":1"),
            std::string::npos);
  EXPECT_NE(response.body.find("\"region_id\":2"), std::string::npos);
  EXPECT_EQ(response.body.find("\"region_id\":1"), std::string::npos);
  EXPECT_EQ(response.body.find("\"region_id\":3"), std::string::npos);
  EXPECT_EQ(CountOccurrences(response.body, "\"region_id\":"), 1U);

  // te::net 剥离首个 '?' 后 query 以 '?' 开头，验证前导 '?' 兼容。
  response = SendRequest(port, "GET", "/api/v1/regions??offset=1&limit=1");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"offset\":1,\"limit\":1"),
            std::string::npos);
  EXPECT_EQ(CountOccurrences(response.body, "\"region_id\":"), 1U);

  response = SendRequest(port, "GET", "/api/v1/regions?offset=3");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"regions\":[]"), std::string::npos);

  response = SendRequest(port, "GET", "/api/v1/regions?limit=5000");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"limit\":1000"), std::string::npos);
  EXPECT_EQ(CountOccurrences(response.body, "\"region_id\":"), 3U);

  response =
      SendRequest(port, "GET", "/api/v1/regions?&&unknown=x&limit=2&&");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"limit\":2"), std::string::npos);
  EXPECT_EQ(CountOccurrences(response.body, "\"region_id\":"), 2U);

  for (const char* target : {
           "/api/v1/regions?offset=-1",
           "/api/v1/regions?offset=abc",
           "/api/v1/regions?offset=999999999999999999999999",
           "/api/v1/regions?offset=+1",
           "/api/v1/regions?offset=",
       }) {
    response = SendRequest(port, "GET", target);
    EXPECT_EQ(response.status, 400) << target;
    EXPECT_EQ(response.status_message, "Bad Request") << target;
    EXPECT_EQ(response.body, "{\"error\":\"invalid offset\"}") << target;
  }

  for (const char* target : {
           "/api/v1/regions?limit=0",
           "/api/v1/regions?limit=-1",
           "/api/v1/regions?limit=abc",
           "/api/v1/regions?limit=999999999999999999999999",
           "/api/v1/regions?limit=",
       }) {
    response = SendRequest(port, "GET", target);
    EXPECT_EQ(response.status, 400) << target;
    EXPECT_EQ(response.status_message, "Bad Request") << target;
    EXPECT_EQ(response.body, "{\"error\":\"invalid limit\"}") << target;
  }

  const std::string oversized =
      "/api/v1/regions?offset=0&pad=" + std::string(4200, 'a');
  response = SendRequest(port, "GET", oversized);
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.status_message, "Bad Request");
  EXPECT_EQ(response.body, "{\"error\":\"query too long\"}");

  server.Stop();
}

TEST(AdminEndpointsTest, RegionsQueryBoundaryConditions) {
  TestEnvironment env;
  ASSERT_TRUE(RunTaskOnLoop(env.loop(), PopulateThreeRegions(&env)));

  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  const std::uint16_t port = server.Port();

  std::string query_4096 = "pad=";
  query_4096 += std::string(4096 - query_4096.size(), 'a');
  ASSERT_EQ(query_4096.size(), 4096U);
  RawResponse response =
      SendRequest(port, "GET", "/api/v1/regions?" + query_4096);
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"regions\":["), std::string::npos);

  std::string query_4097 = "pad=";
  query_4097 += std::string(4097 - query_4097.size(), 'a');
  ASSERT_EQ(query_4097.size(), 4097U);
  response = SendRequest(port, "GET", "/api/v1/regions?" + query_4097);
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body, "{\"error\":\"query too long\"}");

  response = SendRequest(port, "GET", "/api/v1/regions?limit=1000");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"limit\":1000"), std::string::npos);

  response = SendRequest(port, "GET", "/api/v1/regions?limit=1001");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"limit\":1000"), std::string::npos);

  response = SendRequest(port, "GET",
                         "/api/v1/regions?offset=18446744073709551615");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"regions\":[]"), std::string::npos);

  response = SendRequest(port, "GET",
                         "/api/v1/regions?offset=18446744073709551616");
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body, "{\"error\":\"invalid offset\"}");

  response = SendRequest(port, "GET", "/api/v1/regions?offset=000");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"offset\":0,"), std::string::npos);

  response = SendRequest(port, "GET", "/api/v1/regions?limit=000");
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body, "{\"error\":\"invalid limit\"}");

  response = SendRequest(port, "GET", "/api/v1/regions?limit=0&limit=5");
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body, "{\"error\":\"invalid limit\"}");

  response = SendRequest(port, "GET", "/api/v1/regions?limit=5&limit=0");
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.body, "{\"error\":\"invalid limit\"}");

  response = SendRequest(port, "GET", "/api/v1/regions?offset=1&offset=2");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"offset\":2,"), std::string::npos);

  for (const char* target : {
           "/api/v1/regions?offset",
           "/api/v1/regions?limit",
           "/api/v1/regions?offset=%31",
           "/api/v1/regions?offset=1=2",
       }) {
    response = SendRequest(port, "GET", target);
    EXPECT_EQ(response.status, 400) << target;
    EXPECT_EQ(response.status_message, "Bad Request") << target;
  }

  server.Stop();
}

TEST(AdminEndpointsTest, PreRegisteredConflictLeavesNoPartialRoutes) {
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterGetRoute(
      "/api/v1/locks", [](const AdminHttpRequest&) {
        AdminHttpResponse response;
        response.status_code = 200;
        response.status_message = "OK";
        response.body = "{\"preexisting\":true}";
        return response;
      }));

  AdminEndpointsSources sources;
  EXPECT_FALSE(RegisterAdminEndpoints(&server, sources));

  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  const RawResponse locks = SendRequest(server.Port(), "GET", "/api/v1/locks");
  EXPECT_EQ(locks.status, 200);
  EXPECT_EQ(locks.body, "{\"preexisting\":true}");
  for (const char* target : {
           "/api/v1/cluster",
           "/api/v1/regions",
           "/api/v1/tso",
       }) {
    const RawResponse response = SendRequest(server.Port(), "GET", target);
    EXPECT_EQ(response.status, 404) << target;
    EXPECT_EQ(response.status_message, "Not Found") << target;
  }
  server.Stop();
}

TEST(AdminEndpointsTest, IntraBatchDuplicateLeavesNoPartialRoutes) {
  AdminHttpServer server(DefaultOptions());
  AdminHttpServer::RouteHandler handler = [](const AdminHttpRequest&) {
    AdminHttpResponse response;
    response.status_code = 200;
    response.status_message = "OK";
    response.body = "{}";
    return response;
  };
  EXPECT_FALSE(server.RegisterRoutes({
      {"/api/v1/dup", "GET", handler},
      {"/api/v1/dup", "GET", handler},
  }));

  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  const RawResponse response = SendRequest(server.Port(), "GET", "/api/v1/dup");
  EXPECT_EQ(response.status, 404);
  EXPECT_EQ(response.status_message, "Not Found");
  server.Stop();
}

TEST(AdminEndpointsTest, EscapesSpecialCharactersInClusterAndRegionJson) {
  TestEnvironment env;
  MockState& state = env.state();
  const std::uint16_t kv_port = env.kv_port();

  // NUL 让 inet_pton 仅看到合法前缀 127.0.0.1，同时完整保留需转义的地址字节。
  std::string weird_address = "127.0.0.1";
  weird_address.push_back('\0');
  weird_address += "\"\\\n\x01:";
  weird_address += std::to_string(kv_port);
  state.leader_address = weird_address;
  state.region_id = 42;
  state.start_key = "a\"b\\c\nd\x01";
  state.end_key = "z\"b\\c\ne\x01";
  state.epoch_conf_ver = 3;
  state.epoch_version = 4;

  ASSERT_TRUE(RunTaskOnLoop(env.loop(), PrepareEscapingSources(&env)));

  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const std::string expected_address_escaped =
      R"(127.0.0.1\u0000\"\\\n\u0001:)" + std::to_string(kv_port);

  const RawResponse cluster =
      SendRequest(server.Port(), "GET", "/api/v1/cluster");
  EXPECT_EQ(cluster.status, 200);
  EXPECT_EQ(cluster.body,
            "{\"stores\":[{\"address\":\"" + expected_address_escaped +
                "\",\"connected\":true,\"circuit_breaker\":{"
                "\"state\":\"closed\",\"consecutive_failures\":0,"
                "\"half_open_in_flight\":0,\"total_successes\":1,"
                "\"total_failures\":0,\"total_rejected\":0,"
                "\"open_transitions\":0}}]}");

  const RawResponse regions =
      SendRequest(server.Port(), "GET", "/api/v1/regions");
  EXPECT_EQ(regions.status, 200);
  const std::string expected_start = R"(a\"b\\c\nd\u0001)";
  const std::string expected_end = R"(z\"b\\c\ne\u0001)";
  const std::string expected_regions =
      "{\"total_regions\":1,\"offset\":0,\"limit\":100,\"regions\":["
      "{\"region_id\":42,\"start_key\":\"" +
      expected_start + "\",\"start_key_hex\":\"6122625c630a6401\","
      "\"end_key\":\"" +
      expected_end + "\",\"end_key_hex\":\"7a22625c630a6501\","
      "\"epoch_conf_ver\":3,\"epoch_version\":4,"
      "\"leader_peer_id\":7,\"leader_store_id\":9,"
      "\"leader_address\":\"" +
      expected_address_escaped + "\"}]}";
  EXPECT_EQ(regions.body, expected_regions);

  server.Stop();
}

TEST(AdminEndpointsTest, BinaryMvccKeysUseUtf8SafeJsonAndLosslessHex) {
  TestEnvironment env;
  MockState& state = env.state();
  const std::string binary_key("\x80\xff\xfe\x00\x01\xC0\xAF\xED\xA0\x80\xE9\x94",
                               12);
  const std::string utf8_key = "键";
  state.region_id = 42;
  state.start_key = binary_key;
  state.end_key = utf8_key;
  state.epoch_conf_ver = 3;
  state.epoch_version = 4;

  ASSERT_TRUE(
      RunTaskOnLoop(env.loop(), LocateRegionForKey(&env, binary_key)));

  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const RawResponse regions =
      SendRequest(server.Port(), "GET", "/api/v1/regions");
  EXPECT_EQ(regions.status, 200);
  EXPECT_TRUE(HasJsonContentType(regions));

  const std::string expected_regions =
      "{\"total_regions\":1,\"offset\":0,\"limit\":100,\"regions\":["
      "{\"region_id\":42,"
      "\"start_key\":\"\\u0080\\u00ff\\u00fe\\u0000\\u0001"
      "\\u00c0\\u00af\\u00ed\\u00a0\\u0080\\u00e9\\u0094\","
      "\"start_key_hex\":\"80fffe0001c0afeda080e994\","
      "\"end_key\":\"" +
      utf8_key +
      "\",\"end_key_hex\":\"e994ae\","
      "\"epoch_conf_ver\":3,\"epoch_version\":4,"
      "\"leader_peer_id\":7,\"leader_store_id\":9,"
      "\"leader_address\":\"" +
      Endpoint(env.kv_port()) + "\"}]}";
  EXPECT_EQ(regions.body, expected_regions);

  // 除合法 UTF-8 key 外响应不得残留任何原始非法字节。
  std::string remaining = regions.body;
  const std::size_t key_pos = remaining.find(utf8_key);
  ASSERT_NE(key_pos, std::string::npos);
  remaining.erase(key_pos, utf8_key.size());
  for (unsigned char c : remaining) {
    EXPECT_LT(c, 0x80U);
  }

  server.Stop();
}

TEST(AdminEndpointsTest, TsoRefreshParameterNeverTriggersRpc) {
  TestEnvironment env;
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  RawResponse response =
      SendRequest(server.Port(), "GET", "/api/v1/tso?refresh=1");
  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(response.body,
            "{\"valid\":false,\"last_tso\":0,\"last_latency_us\":0,"
            "\"updated_at_unix_ms\":0,\"fetch_successes\":0,"
            "\"fetch_failures\":0}");
  EXPECT_EQ(env.state().tso_request_count.load(), 0U);

  ASSERT_TRUE(RunTaskOnLoop(env.loop(), FetchTso(&env)));
  EXPECT_EQ(env.state().tso_request_count.load(), 1U);

  response = SendRequest(server.Port(), "GET", "/api/v1/tso?refresh=1");
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("\"valid\":true"), std::string::npos);
  EXPECT_NE(response.body.find("\"fetch_successes\":1"),
            std::string::npos);
  EXPECT_EQ(env.state().tso_request_count.load(), 1U);

  server.Stop();
}

TEST(AdminEndpointsTest, NullSourcesReturn503ServiceUnavailable) {
  AdminEndpointsSources empty_sources;
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, empty_sources));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  for (const char* target : {
           "/api/v1/cluster",
           "/api/v1/regions",
           "/api/v1/locks",
           "/api/v1/tso",
       }) {
    const RawResponse response = SendRequest(server.Port(), "GET", target);
    EXPECT_EQ(response.status, 503) << target;
    EXPECT_EQ(response.status_message, "Service Unavailable") << target;
    EXPECT_TRUE(HasJsonContentType(response)) << target;
    EXPECT_EQ(response.body, "{\"error\":\"source unavailable\"}") << target;
  }
  server.Stop();

  TestEnvironment env;
  AdminEndpointsSources partial_sources;
  partial_sources.kv_client = env.kv_client();
  AdminHttpServer partial_server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&partial_server, partial_sources));
  ASSERT_TRUE(partial_server.Start(&error)) << error;

  const RawResponse cluster =
      SendRequest(partial_server.Port(), "GET", "/api/v1/cluster");
  EXPECT_EQ(cluster.status, 200);
  EXPECT_EQ(cluster.body, "{\"stores\":[]}");
  for (const char* target : {
           "/api/v1/regions",
           "/api/v1/locks",
           "/api/v1/tso",
       }) {
    const RawResponse response =
        SendRequest(partial_server.Port(), "GET", target);
    EXPECT_EQ(response.status, 503) << target;
    EXPECT_EQ(response.body, "{\"error\":\"source unavailable\"}") << target;
  }
  partial_server.Stop();
}

TEST(AdminEndpointsTest, NonGetMethodsReturn405WithAllowGet) {
  AdminHttpServer server(DefaultOptions());
  AdminEndpointsSources sources;
  ASSERT_TRUE(RegisterAdminEndpoints(&server, sources));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  const std::uint16_t port = server.Port();

  for (const char* target : {
           "/api/v1/cluster",
           "/api/v1/regions",
           "/api/v1/locks",
           "/api/v1/tso",
       }) {
    const RawResponse post = SendRequest(port, "POST", target);
    EXPECT_EQ(post.status, 405) << target;
    EXPECT_EQ(post.status_message, "Method Not Allowed") << target;
    const auto allow = post.headers.find("allow");
    ASSERT_NE(allow, post.headers.end()) << target;
    EXPECT_EQ(allow->second, "GET") << target;
    EXPECT_EQ(post.body, "{\"error\":\"method not allowed\"}") << target;

    const RawResponse patch = SendRequest(port, "PATCH", target);
    EXPECT_EQ(patch.status, 400) << target;
    EXPECT_EQ(patch.status_message, "Bad Request") << target;
  }
  server.Stop();
}

TEST(AdminEndpointsTest, ConcurrentRequestsDuringBackgroundUpdates) {
  TestEnvironment env;
  MockState& state = env.state();
  state.region_id = 1;
  state.start_key.clear();
  state.end_key = "z";
  state.epoch_conf_ver = 0;
  state.epoch_version = 1;
  state.increment_epoch = true;

  AdminHttpServerOptions options = DefaultOptions();
  options.io_threads = 2;
  AdminHttpServer server(options);
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  constexpr int kClientThreads = 4;
  constexpr int kRequestsPerClient = 16;
  const char* const targets[] = {
      "/api/v1/cluster",
      "/api/v1/regions?offset=0&limit=10",
      "/api/v1/locks",
      "/api/v1/tso?refresh=1",
  };

  std::atomic<int> failures{0};
  std::atomic<bool> start_clients{false};
  std::atomic<int> remaining{kClientThreads};
  std::vector<std::thread> clients;
  clients.reserve(kClientThreads);
  for (int i = 0; i < kClientThreads; ++i) {
    clients.emplace_back([&, i, port = server.Port()] {
      while (!start_clients.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      HttpClient client(port);
      if (!client.valid()) {
        failures.fetch_add(1, std::memory_order_relaxed);
      } else {
        for (int j = 0; j < kRequestsPerClient; ++j) {
          std::string request = "GET ";
          request += targets[(i + j) % 4];
          request += " HTTP/1.1\r\nHost: localhost\r\n\r\n";
          if (!client.Send(request)) {
            failures.fetch_add(1, std::memory_order_relaxed);
            break;
          }
          const RawResponse response = client.ReadResponse();
          const bool ok =
              response.status == 200 && HasJsonContentType(response) &&
              !response.body.empty() && response.body.front() == '{' &&
              response.body.back() == '}';
          if (!ok) {
            failures.fetch_add(1, std::memory_order_relaxed);
            break;
          }
        }
      }
      remaining.fetch_sub(1, std::memory_order_release);
    });
  }

  BackgroundSummary summary;
  auto driver = DriveTask(
      RunBackgroundUpdates(&env, &start_clients, &remaining, &summary));
  bool timed_out = false;
  const auto timer_id = env.loop()->RunAfter(15000, [&] {
    timed_out = true;
    env.loop()->Quit();
  });
  env.loop()->QueueInLoop([&driver] { driver.Resume(); });
  env.loop()->Loop();
  env.loop()->CancelTimer(timer_id);

  for (auto& client : clients) {
    client.join();
  }
  server.Stop();

  EXPECT_FALSE(timed_out);
  EXPECT_FALSE(summary.exception);
  EXPECT_TRUE(summary.all_ok);
  EXPECT_EQ(failures.load(), 0);
  EXPECT_GE(summary.iterations, 2U);

  EXPECT_GT(env.tso_client()->GetCachedTsoSnapshot().fetch_successes, 1U);
  EXPECT_GT(env.lock_resolver()->GetStatsSnapshot().resolve_attempts, 1U);
  const std::vector<StoreSnapshot> stores =
      env.kv_client()->GetStoreSnapshots();
  ASSERT_EQ(stores.size(), 1U);
  EXPECT_GT(stores[0].circuit_breaker.total_successes, 1U);
  EXPECT_EQ(env.region_cache()->GetRegionSnapshots(0, 10).total_regions, 1U);
}

TEST(AdminEndpointsTest, RegistrationValidatesArgumentsAndServerState) {
  AdminEndpointsSources sources;
  EXPECT_FALSE(RegisterAdminEndpoints(nullptr, sources));

  AdminHttpServer server(DefaultOptions());
  EXPECT_TRUE(RegisterAdminEndpoints(&server, sources));
  EXPECT_FALSE(RegisterAdminEndpoints(&server, sources));

  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  EXPECT_FALSE(RegisterAdminEndpoints(&server, sources));
  server.Stop();

  AdminHttpServer started(DefaultOptions());
  ASSERT_TRUE(started.Start(&error)) << error;
  EXPECT_FALSE(RegisterAdminEndpoints(&started, sources));
  started.Stop();
}

}  // namespace
}  // namespace raftproxy

#endif  // RAFTPROXY_ENABLE_ADMIN_HTTP
