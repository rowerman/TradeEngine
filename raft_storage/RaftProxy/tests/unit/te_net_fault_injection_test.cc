#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "pd.pb.h"
#include "rpc_kv.pb.h"
#include "raftkv/common/status.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/kv_methods.h"
#include "raftkv/rpc/rpc_server.h"
#include "raftpd/common/pd_methods.h"
#include "raftproxy/protocol/resp_parser.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/route/pd_client.h"
#include "raftproxy/route/region_cache.h"
#include "raftproxy/server/client_session.h"
#include "raftproxy/server/command_dispatcher.h"
#include "raftproxy/server/session_handler.h"
#include "raftproxy/server/te_net_proxy_server.h"
#include "raftproxy/storage_client/circuit_breaker.h"
#include "raftproxy/storage_client/kv_backend_client.h"
#include "raftproxy/txn/lock_resolver.h"
#include "raftproxy/txn/mvcc_codec.h"
#include "raftproxy/txn/txn_context.h"
#include "raftproxy/txn/txn_coordinator.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"

namespace raftproxy {
namespace {

std::string Endpoint(uint16_t port) {
  return "127.0.0.1:" + std::to_string(port);
}

// 编码 RESP 命令数组，用于真实 TCP 客户端请求。
std::string MakeRespCommand(std::initializer_list<std::string_view> args) {
  std::string command = "*" + std::to_string(args.size()) + "\r\n";
  for (std::string_view arg : args) {
    command += "$" + std::to_string(arg.size()) + "\r\n";
    command.append(arg.data(), arg.size());
    command += "\r\n";
  }
  return command;
}

// 连接代理监听端口；失败返回 -1。
int ConnectTo(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  timeval timeout{};
  timeout.tv_sec = 3;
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
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return false;
    }
    written += static_cast<std::size_t>(count);
  }
  return true;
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

// 带缓冲的 RESP 客户端连接，支持顺序命令与响应解析。
class RespConnection {
 public:
  explicit RespConnection(int fd) : fd_(fd) {}
  ~RespConnection() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  RespConnection(const RespConnection&) = delete;
  RespConnection& operator=(const RespConnection&) = delete;

  int fd() const { return fd_; }

  bool Write(std::string_view text) { return WriteAll(fd_, text); }

  std::optional<RespValue> Read() {
    char buffer[4096];
    while (true) {
      RespValue value;
      std::size_t consumed = 0;
      const ParseResult result = TryParse(pending_, &value, &consumed);
      if (result == ParseResult::kOk) {
        pending_.erase(0, consumed);
        return value;
      }
      if (result == ParseResult::kProtocolError) {
        return std::nullopt;
      }
      const ssize_t count = ::recv(fd_, buffer, sizeof(buffer), 0);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        return std::nullopt;
      }
      pending_.append(buffer, static_cast<std::size_t>(count));
    }
  }

  std::optional<RespValue> Execute(
      std::initializer_list<std::string_view> args) {
    if (!Write(MakeRespCommand(args))) {
      return std::nullopt;
    }
    return Read();
  }

 private:
  int fd_;
  std::string pending_;
};

void ExpectSimple(const std::optional<RespValue>& response,
                  std::string_view expected) {
  ASSERT_TRUE(response.has_value());
  ASSERT_EQ(response->type, RespType::kSimpleString);
  EXPECT_EQ(response->text, expected);
}

void ExpectBulk(const std::optional<RespValue>& response,
                std::string_view expected) {
  ASSERT_TRUE(response.has_value());
  ASSERT_EQ(response->type, RespType::kBulkString);
  EXPECT_EQ(response->text, expected);
}

void ExpectError(const std::optional<RespValue>& response,
                 std::string_view fragment = {}) {
  ASSERT_TRUE(response.has_value());
  ASSERT_EQ(response->type, RespType::kError);
  EXPECT_EQ(response->text.rfind("ERR", 0), 0U) << response->text;
  if (!fragment.empty()) {
    EXPECT_NE(response->text.find(fragment), std::string::npos)
        << response->text;
  }
}

// 事务时间戳源：严格递增，保证预置历史版本早于新事务时间戳。
class MonotonicTimestampOracle final : public TxnTimestampOracle {
 public:
  Task<StatusOr<std::uint64_t>> GetTimestamp() override {
    co_return next_.fetch_add(1, std::memory_order_relaxed);
  }

 private:
  std::atomic<std::uint64_t> next_{1000};
};

struct MockRoute {
  std::string start_key;
  std::string end_key;
  uint64_t region_id = 0;
  uint64_t epoch_conf_ver = 1;
  uint64_t epoch_version = 1;
  uint64_t store_id = 0;
  std::size_t store_index = 0;
};

MockRoute MakeRoute(std::string start_key, std::string end_key,
                    std::size_t store_index, uint64_t region_id,
                    uint64_t epoch_version) {
  MockRoute route;
  route.start_key = std::move(start_key);
  route.end_key = std::move(end_key);
  route.store_index = store_index;
  route.region_id = region_id;
  route.epoch_version = epoch_version;
  route.epoch_conf_ver = epoch_version;
  route.store_id = 10 + store_index;
  return route;
}

enum class StoreFault {
  kNone,
  kBusinessInternal,
  kTransportTimeout,
  kTransportIOError,
};

struct MockStoreState {
  std::map<std::string, std::string> values;
  StoreFault fault = StoreFault::kNone;
  uint64_t delay_ms = 0;
  bool reject_not_leader = false;
  std::string reject_message = "epoch stale: region split";
  std::atomic<uint64_t> served{0};
  std::atomic<uint64_t> not_leader_rejections{0};
};

// Mock PD/KV 集群；所有非原子状态只在 backend EventLoop 线程访问。
class MockCluster {
 public:
  MockCluster(raftkv::EventLoop* loop, std::size_t store_count)
      : loop_(loop),
        pd_server_(loop, "fault-pd", 0),
        routes_(std::make_shared<std::vector<MockRoute>>()),
        addresses_(std::make_shared<std::vector<std::string>>(store_count)) {
    for (std::size_t index = 0; index < store_count; ++index) {
      servers_.push_back(std::make_unique<raftkv::RpcServer>(
          loop, "fault-store-" + std::to_string(index), 0));
      states_.push_back(std::make_shared<MockStoreState>());
    }
  }

  ~MockCluster() {
    pd_server_.Stop();
    for (auto& server : servers_) {
      server->Stop();
    }
  }

  MockCluster(const MockCluster&) = delete;
  MockCluster& operator=(const MockCluster&) = delete;

  bool Start() {
    for (std::size_t index = 0; index < servers_.size(); ++index) {
      if (!RegisterStoreHandlers(servers_[index].get(), states_[index]).ok()) {
        return false;
      }
    }
    if (!RegisterPdHandler().ok()) {
      return false;
    }
    for (auto& server : servers_) {
      if (!server->Start().ok()) {
        return false;
      }
    }
    for (std::size_t index = 0; index < servers_.size(); ++index) {
      (*addresses_)[index] = Endpoint(servers_[index]->Port());
    }
    return pd_server_.Start().ok();
  }

  void SetRoutes(std::vector<MockRoute> routes) {
    *routes_ = std::move(routes);
  }

  void SetFault(std::size_t store_index, StoreFault fault) {
    states_[store_index]->fault = fault;
  }

  void SetDelay(std::size_t store_index, uint64_t delay_ms) {
    states_[store_index]->delay_ms = delay_ms;
  }

  void SetRejectNotLeader(std::size_t store_index, bool reject,
                          std::string message = "epoch stale: region split") {
    states_[store_index]->reject_not_leader = reject;
    states_[store_index]->reject_message = std::move(message);
  }

  void PutRaw(std::size_t store_index, std::string key, std::string value) {
    states_[store_index]->values.insert_or_assign(
        std::move(key), std::move(value));
  }

  void PutDataRecord(std::size_t store_index, std::string_view user_key,
                     uint64_t start_ts, std::string_view value) {
    StatusOr<std::string> key = EncodeDataKey(user_key, start_ts);
    if (key.ok()) {
      PutRaw(store_index, std::move(key).value(), std::string(value));
    }
  }

  void PutWriteRecord(std::size_t store_index, std::string_view user_key,
                      uint64_t start_ts, uint64_t commit_ts,
                      MvccOperation operation) {
    MvccWriteRecord record;
    record.start_ts = start_ts;
    record.operation = operation;
    StatusOr<std::string> key = EncodeWriteKey(user_key, commit_ts);
    StatusOr<std::string> value = EncodeWriteValue(record);
    if (key.ok() && value.ok()) {
      PutRaw(store_index, std::move(key).value(), std::move(value).value());
    }
  }

  void PutLockRecord(std::size_t store_index, std::string_view user_key,
                     std::string_view primary_key, uint64_t start_ts,
                     uint64_t ttl_ms, uint64_t expire_at_ms) {
    MvccLockRecord record;
    record.primary_key.assign(primary_key);
    record.start_ts = start_ts;
    record.ttl_ms = ttl_ms;
    record.expire_at_ms = expire_at_ms;
    StatusOr<std::string> key = EncodeLockKey(user_key);
    StatusOr<std::string> value = EncodeLockValue(record);
    if (key.ok() && value.ok()) {
      PutRaw(store_index, std::move(key).value(), std::move(value).value());
    }
  }

  bool HasLock(std::size_t store_index, std::string_view user_key) const {
    StatusOr<std::string> key = EncodeLockKey(user_key);
    if (!key.ok()) {
      return false;
    }
    return states_[store_index]->values.find(key.value()) !=
           states_[store_index]->values.end();
  }

  std::optional<std::string> GetRaw(std::size_t store_index,
                                    std::string_view key) const {
    auto iterator = states_[store_index]->values.find(std::string(key));
    if (iterator == states_[store_index]->values.end()) {
      return std::nullopt;
    }
    return iterator->second;
  }

  // 将源 Store 数据按分裂点迁移到左右两个新 Store。
  void SplitRawData(std::size_t source, std::string_view split_key,
                    std::size_t left, std::size_t right) {
    states_[left]->values.clear();
    states_[right]->values.clear();
    for (const auto& [key, value] : states_[source]->values) {
      if (key < split_key) {
        states_[left]->values.insert_or_assign(key, value);
      } else {
        states_[right]->values.insert_or_assign(key, value);
      }
    }
  }

  uint16_t pd_port() const { return pd_server_.Port(); }

  uint64_t TotalServed() const {
    uint64_t total = 0;
    for (const auto& state : states_) {
      total += state->served.load(std::memory_order_relaxed);
    }
    return total;
  }

  uint64_t NotLeaderRejections(std::size_t store_index) const {
    return states_[store_index]->not_leader_rejections.load(
        std::memory_order_relaxed);
  }

 private:
  template <typename Response>
  void ReplyResponse(raftkv::RpcReplyCallback done,
                     std::shared_ptr<Response> response,
                     uint64_t delay_ms) {
    if (delay_ms == 0) {
      done(raftkv::Status::OK(), response.get());
      return;
    }
    loop_->RunAfter(
        delay_ms,
        [done = std::move(done), response = std::move(response)]() {
          done(raftkv::Status::OK(), response.get());
        });
  }

  void ReplyError(raftkv::RpcReplyCallback done, raftkv::Status status,
                  uint64_t delay_ms) {
    if (delay_ms == 0) {
      done(std::move(status), nullptr);
      return;
    }
    loop_->RunAfter(
        delay_ms,
        [done = std::move(done), status = std::move(status)]() {
          done(status, nullptr);
        });
  }

  // 故障注入优先于正常业务处理；返回 true 表示已回复。
  template <typename Response>
  bool HandleFault(const std::shared_ptr<MockStoreState>& state,
                   const raftkv::RpcReplyCallback& done) {
    if (state->fault == StoreFault::kTransportTimeout) {
      ReplyError(done, raftkv::Status::Timeout("injected transport timeout"),
                 state->delay_ms);
      return true;
    }
    if (state->fault == StoreFault::kTransportIOError) {
      ReplyError(done, raftkv::Status::IOError("injected transport io error"),
                 state->delay_ms);
      return true;
    }
    if (state->fault == StoreFault::kBusinessInternal) {
      auto response = std::make_shared<Response>();
      response->set_status(raftkv::proto::STATUS_CODE_INTERNAL);
      response->set_message("injected backend unavailable");
      ReplyResponse(done, std::move(response), state->delay_ms);
      return true;
    }
    return false;
  }

  template <typename Response>
  bool HandleRejectNotLeader(const std::shared_ptr<MockStoreState>& state,
                             const raftkv::RpcReplyCallback& done) {
    if (!state->reject_not_leader) {
      return false;
    }
    state->not_leader_rejections.fetch_add(1, std::memory_order_relaxed);
    auto response = std::make_shared<Response>();
    response->set_status(raftkv::proto::STATUS_CODE_NOT_LEADER);
    response->set_message(state->reject_message);
    ReplyResponse(done, std::move(response), state->delay_ms);
    return true;
  }

  void HandleGet(const std::shared_ptr<MockStoreState>& state,
                 const raftkv::RpcFrame& frame,
                 raftkv::RpcReplyCallback done) {
    raftkv::proto::KvGetRequest request;
    if (!request.ParseFromString(frame.payload)) {
      done(raftkv::Status::InvalidArgument("invalid get request"), nullptr);
      return;
    }
    state->served.fetch_add(1, std::memory_order_relaxed);
    if (HandleFault<raftkv::proto::KvGetResponse>(state, done) ||
        HandleRejectNotLeader<raftkv::proto::KvGetResponse>(state, done)) {
      return;
    }
    auto response = std::make_shared<raftkv::proto::KvGetResponse>();
    auto iterator = state->values.find(request.key());
    if (iterator == state->values.end()) {
      response->set_status(raftkv::proto::STATUS_CODE_NOT_FOUND);
    } else {
      response->set_status(raftkv::proto::STATUS_CODE_OK);
      response->set_value(iterator->second);
    }
    ReplyResponse(done, std::move(response), state->delay_ms);
  }

  void HandlePut(const std::shared_ptr<MockStoreState>& state,
                 const raftkv::RpcFrame& frame,
                 raftkv::RpcReplyCallback done) {
    raftkv::proto::KvPutRequest request;
    if (!request.ParseFromString(frame.payload)) {
      done(raftkv::Status::InvalidArgument("invalid put request"), nullptr);
      return;
    }
    state->served.fetch_add(1, std::memory_order_relaxed);
    if (HandleFault<raftkv::proto::KvPutResponse>(state, done) ||
        HandleRejectNotLeader<raftkv::proto::KvPutResponse>(state, done)) {
      return;
    }
    state->values.insert_or_assign(request.key(), request.value());
    auto response = std::make_shared<raftkv::proto::KvPutResponse>();
    response->set_status(raftkv::proto::STATUS_CODE_OK);
    ReplyResponse(done, std::move(response), state->delay_ms);
  }

  void HandleDelete(const std::shared_ptr<MockStoreState>& state,
                    const raftkv::RpcFrame& frame,
                    raftkv::RpcReplyCallback done) {
    raftkv::proto::KvDeleteRequest request;
    if (!request.ParseFromString(frame.payload)) {
      done(raftkv::Status::InvalidArgument("invalid delete request"),
           nullptr);
      return;
    }
    state->served.fetch_add(1, std::memory_order_relaxed);
    if (HandleFault<raftkv::proto::KvDeleteResponse>(state, done) ||
        HandleRejectNotLeader<raftkv::proto::KvDeleteResponse>(state, done)) {
      return;
    }
    const bool existed = state->values.erase(request.key()) > 0;
    auto response = std::make_shared<raftkv::proto::KvDeleteResponse>();
    response->set_status(existed ? raftkv::proto::STATUS_CODE_OK
                                 : raftkv::proto::STATUS_CODE_NOT_FOUND);
    ReplyResponse(done, std::move(response), state->delay_ms);
  }

  void HandleScan(const std::shared_ptr<MockStoreState>& state,
                  const raftkv::RpcFrame& frame,
                  raftkv::RpcReplyCallback done) {
    raftkv::proto::KvScanRequest request;
    if (!request.ParseFromString(frame.payload)) {
      done(raftkv::Status::InvalidArgument("invalid scan request"), nullptr);
      return;
    }
    state->served.fetch_add(1, std::memory_order_relaxed);
    if (HandleFault<raftkv::proto::KvScanResponse>(state, done) ||
        HandleRejectNotLeader<raftkv::proto::KvScanResponse>(state, done)) {
      return;
    }
    auto response = std::make_shared<raftkv::proto::KvScanResponse>();
    response->set_status(raftkv::proto::STATUS_CODE_OK);
    auto iterator = state->values.lower_bound(request.start_key());
    uint32_t added = 0;
    while (iterator != state->values.end()) {
      if (!request.end_key().empty() &&
          iterator->first >= request.end_key()) {
        break;
      }
      if (added >= request.limit()) {
        response->set_has_more(true);
        break;
      }
      raftkv::proto::KvEntry* entry = response->add_entries();
      entry->set_key(iterator->first);
      entry->set_value(iterator->second);
      ++added;
      ++iterator;
    }
    ReplyResponse(done, std::move(response), state->delay_ms);
  }

  void HandleBatchWrite(const std::shared_ptr<MockStoreState>& state,
                        const raftkv::RpcFrame& frame,
                        raftkv::RpcReplyCallback done) {
    raftkv::proto::KvBatchWriteRequest request;
    if (!request.ParseFromString(frame.payload)) {
      done(raftkv::Status::InvalidArgument("invalid batch request"),
           nullptr);
      return;
    }
    state->served.fetch_add(1, std::memory_order_relaxed);
    if (HandleFault<raftkv::proto::KvBatchWriteResponse>(state, done) ||
        HandleRejectNotLeader<raftkv::proto::KvBatchWriteResponse>(
            state, done)) {
      return;
    }
    auto response = std::make_shared<raftkv::proto::KvBatchWriteResponse>();
    for (const raftkv::proto::KvWriteCondition& condition :
         request.conditions()) {
      bool satisfied = false;
      switch (condition.type()) {
        case raftkv::proto::KV_WRITE_CONDITION_TYPE_KEY_NOT_EXISTS:
          satisfied = state->values.find(condition.key()) ==
                      state->values.end();
          break;
        case raftkv::proto::KV_WRITE_CONDITION_TYPE_KEY_EQUALS: {
          auto iterator = state->values.find(condition.key());
          satisfied = iterator != state->values.end() &&
                      iterator->second == condition.value();
          break;
        }
        case raftkv::proto::KV_WRITE_CONDITION_TYPE_RANGE_EMPTY: {
          auto iterator = state->values.lower_bound(condition.key());
          satisfied = iterator == state->values.end() ||
                      iterator->first >= condition.end_key();
          break;
        }
        default:
          satisfied = false;
          break;
      }
      if (!satisfied) {
        response->set_status(raftkv::proto::STATUS_CODE_INVALID_ARGUMENT);
        response->set_message("condition failed");
        ReplyResponse(done, std::move(response), state->delay_ms);
        return;
      }
    }
    for (const raftkv::proto::KvWrite& write : request.writes()) {
      if (write.type() == raftkv::proto::KV_COMMAND_TYPE_PUT) {
        state->values.insert_or_assign(write.key(), write.value());
      } else if (write.type() == raftkv::proto::KV_COMMAND_TYPE_DELETE) {
        state->values.erase(write.key());
      } else {
        response->set_status(raftkv::proto::STATUS_CODE_INVALID_ARGUMENT);
        response->set_message("invalid write type");
        ReplyResponse(done, std::move(response), state->delay_ms);
        return;
      }
    }
    response->set_status(raftkv::proto::STATUS_CODE_OK);
    ReplyResponse(done, std::move(response), state->delay_ms);
  }

  raftkv::Status RegisterStoreHandlers(raftkv::RpcServer* server,
                                       std::shared_ptr<MockStoreState> state) {
    raftkv::Status status = server->RegisterMethod(
        raftkv::kKvGetRpcMethod,
        [this, state](const raftkv::RpcFrame& frame,
                      raftkv::RpcReplyCallback done) {
          HandleGet(state, frame, std::move(done));
        });
    if (!status.ok()) {
      return status;
    }
    status = server->RegisterMethod(
        raftkv::kKvPutRpcMethod,
        [this, state](const raftkv::RpcFrame& frame,
                      raftkv::RpcReplyCallback done) {
          HandlePut(state, frame, std::move(done));
        });
    if (!status.ok()) {
      return status;
    }
    status = server->RegisterMethod(
        raftkv::kKvDeleteRpcMethod,
        [this, state](const raftkv::RpcFrame& frame,
                      raftkv::RpcReplyCallback done) {
          HandleDelete(state, frame, std::move(done));
        });
    if (!status.ok()) {
      return status;
    }
    status = server->RegisterMethod(
        raftkv::kKvScanRpcMethod,
        [this, state](const raftkv::RpcFrame& frame,
                      raftkv::RpcReplyCallback done) {
          HandleScan(state, frame, std::move(done));
        });
    if (!status.ok()) {
      return status;
    }
    return server->RegisterMethod(
        raftkv::kKvBatchWriteRpcMethod,
        [this, state](const raftkv::RpcFrame& frame,
                      raftkv::RpcReplyCallback done) {
          HandleBatchWrite(state, frame, std::move(done));
        });
  }

  raftkv::Status RegisterPdHandler() {
    return pd_server_.RegisterMethod(
        raftpd::kPdGetRegionRpcMethod,
        [this](const raftkv::RpcFrame& frame,
               raftkv::RpcReplyCallback done) {
          raftpd::proto::GetRegionRequest request;
          if (!request.ParseFromString(frame.payload)) {
            done(raftkv::Status::InvalidArgument(
                     "invalid region request"),
                 nullptr);
            return;
          }
          auto response =
              std::make_shared<raftpd::proto::GetRegionResponse>();
          for (const MockRoute& route : *routes_) {
            const std::string& key = request.key();
            if (route.start_key <= key &&
                (route.end_key.empty() || key < route.end_key)) {
              auto* region = response->mutable_region();
              region->set_id(route.region_id);
              region->set_start_key(route.start_key);
              region->set_end_key(route.end_key);
              region->mutable_epoch()->set_conf_ver(route.epoch_conf_ver);
              region->mutable_epoch()->set_version(route.epoch_version);
              response->mutable_leader()->set_id(7);
              response->mutable_leader()->set_store_id(route.store_id);
              response->mutable_leader_store()->set_id(route.store_id);
              response->mutable_leader_store()->set_address(
                  (*addresses_)[route.store_index]);
              ReplyResponse(std::move(done), std::move(response), 0);
              return;
            }
          }
          response->set_error("NotFound: no matching region");
          ReplyResponse(std::move(done), std::move(response), 0);
        });
  }

  raftkv::EventLoop* loop_;
  raftkv::RpcServer pd_server_;
  std::vector<std::unique_ptr<raftkv::RpcServer>> servers_;
  std::vector<std::shared_ptr<MockStoreState>> states_;
  std::shared_ptr<std::vector<MockRoute>> routes_;
  std::shared_ptr<std::vector<std::string>> addresses_;
};

// 双 Loop 端到端夹具：真实 te::net 前端 + raftkv::EventLoop 后端。
class FaultInjectionTest : public ::testing::Test {
 protected:
  FaultInjectionTest() {
    frontend_loop_ = frontend_thread_.StartLoop();
    backend_thread_ = std::thread([this] {
      raftkv::EventLoop loop;
      {
        std::lock_guard<std::mutex> lock(backend_mutex_);
        backend_loop_ = &loop;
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

  ~FaultInjectionTest() override {
    // 四步顺序：服务停机 -> 后端组件与 Mock 清理 -> 停后端 Loop -> 停前端 Loop。
    if (server_) {
      server_->Stop();
      server_.reset();
    }
    raftkv::EventLoop* loop = nullptr;
    {
      std::lock_guard<std::mutex> lock(backend_mutex_);
      loop = backend_loop_;
    }
    if (loop != nullptr) {
      RunOnBackend([this] { ResetBackend(); });
      {
        std::lock_guard<std::mutex> lock(backend_mutex_);
        if (backend_loop_ != nullptr) {
          backend_loop_->Quit();
        }
      }
    }
    if (backend_thread_.joinable()) {
      backend_thread_.join();
    }
  }

  bool InitBackend(std::size_t store_count,
                   const KvBackendClientOptions& backend_options) {
    bool ok = false;
    RunOnBackend([&] {
      cluster_ = std::make_unique<MockCluster>(backend_loop_, store_count);
      if (!cluster_->Start()) {
        cluster_.reset();
        return;
      }
      PdClientOptions pd_options;
      pd_options.endpoint = Endpoint(cluster_->pd_port());
      pd_options.rpc_timeout_ms = 1000;
      pd_options.retry_interval_ms = 2;
      pd_options.max_attempts = 100;
      pd_options.max_redirects = 2;
      pd_client_ = std::make_unique<PdClient>(backend_loop_, pd_options);
      region_cache_ =
          std::make_unique<RegionCache>(backend_loop_, pd_client_.get());
      kv_client_ = std::make_unique<KvBackendClient>(
          backend_loop_, region_cache_.get(), backend_options);
      dispatcher_ = std::make_unique<CommandDispatcher>(kv_client_.get());
      txn_backend_ =
          std::make_unique<KvTxnBackend>(region_cache_.get(), kv_client_.get());
      lock_resolver_ = std::make_unique<LockResolver>(txn_backend_.get());
      TxnCoordinatorOptions coordinator_options;
      coordinator_options.lock_ttl_ms = 3000;
      coordinator_ = std::make_unique<TxnCoordinator>(
          &oracle_, txn_backend_.get(), lock_resolver_.get(),
          coordinator_options);
      ok = true;
    });
    return ok;
  }

  bool StartProxyServer(TeNetProxyServerOptions options = {}) {
    options.listen_ip = "127.0.0.1";
    options.port = 0;
    server_ = std::make_unique<TeNetProxyServer>(
        frontend_loop_, backend_loop_, std::move(options),
        [this]() -> std::unique_ptr<SessionHandler> {
          return std::make_unique<ClientSession>(
              dispatcher_.get(), &oracle_, txn_backend_.get(),
              lock_resolver_.get(), coordinator_.get());
        });
    return server_->Start().ok();
  }

  void ResetBackend() {
    // 依赖逆序释放，避免析构期回查已销毁组件。
    coordinator_.reset();
    lock_resolver_.reset();
    dispatcher_.reset();
    txn_backend_.reset();
    kv_client_.reset();
    region_cache_.reset();
    pd_client_.reset();
    cluster_.reset();
  }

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
        cv.notify_all();
      }
    });
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&done] { return done; });
  }

  CircuitBreakerSnapshot FirstBreakerSnapshot() const {
    const std::vector<StoreSnapshot> snapshots =
        kv_client_->GetStoreSnapshots();
    if (snapshots.empty()) {
      return CircuitBreakerSnapshot{};
    }
    return snapshots.front().circuit_breaker;
  }

  void WaitForIdle(int timeout_ms = 5000) {
    ASSERT_TRUE(WaitUntil(
        [this] { return server_->InFlightTaskCount() == 0; }, timeout_ms));
  }

  te::net::EventLoopThread frontend_thread_;
  te::net::EventLoop* frontend_loop_ = nullptr;
  std::thread backend_thread_;
  std::mutex backend_mutex_;
  std::condition_variable backend_cv_;
  bool backend_ready_ = false;
  raftkv::EventLoop* backend_loop_ = nullptr;

  MonotonicTimestampOracle oracle_;
  std::unique_ptr<MockCluster> cluster_;
  std::unique_ptr<PdClient> pd_client_;
  std::unique_ptr<RegionCache> region_cache_;
  std::unique_ptr<KvBackendClient> kv_client_;
  std::unique_ptr<CommandDispatcher> dispatcher_;
  std::unique_ptr<KvTxnBackend> txn_backend_;
  std::unique_ptr<LockResolver> lock_resolver_;
  std::unique_ptr<TxnCoordinator> coordinator_;
  std::unique_ptr<TeNetProxyServer> server_;
};

// 场景 a：Mock KV 故障注入 -> RESP 错误/熔断 -> 恢复后正常读写。
TEST_F(FaultInjectionTest, BackendOutageAndRecovery) {
  KvBackendClientOptions options;
  options.rpc_timeout_ms = 1000;
  options.max_attempts = 3;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 4;
  options.circuit_breaker.failure_threshold = 2;
  options.circuit_breaker.open_duration_ms = 150;
  options.circuit_breaker.half_open_max_calls = 1;
  ASSERT_TRUE(InitBackend(1, options));
  RunOnBackend([&] {
    cluster_->SetRoutes({MakeRoute("", "", 0, 300, 1)});
  });
  ASSERT_TRUE(StartProxyServer());

  RespConnection conn(ConnectTo(server_->Port()));
  ASSERT_GE(conn.fd(), 0);
  ExpectSimple(conn.Execute({"SET", "alpha", "v1"}), "OK");
  ExpectBulk(conn.Execute({"GET", "alpha"}), "v1");

  // 业务层不可用：立即返回 -ERR，不挂起在途协程。
  RunOnBackend([&] {
    cluster_->SetFault(0, StoreFault::kBusinessInternal);
  });
  ExpectError(conn.Execute({"GET", "alpha"}), "injected backend unavailable");
  WaitForIdle();
  RunOnBackend([&] { cluster_->SetFault(0, StoreFault::kNone); });
  ExpectBulk(conn.Execute({"GET", "alpha"}), "v1");

  // 传输超时触发熔断：连续失败达到阈值后返回标准 RESP 错误。
  RunOnBackend([&] {
    cluster_->SetFault(0, StoreFault::kTransportTimeout);
  });
  // 重试耗尽后可能返回熔断拒绝，也可能在阈值前返回原始传输错误。
  const auto timeout_response = conn.Execute({"GET", "alpha"});
  ExpectError(timeout_response);
  ASSERT_TRUE(timeout_response.has_value());
  EXPECT_TRUE(
      timeout_response->text.find("熔断中") != std::string::npos ||
      timeout_response->text.find("injected transport timeout") !=
          std::string::npos)
      << timeout_response->text;
  WaitForIdle();
  const CircuitBreakerSnapshot opened = FirstBreakerSnapshot();
  EXPECT_GE(opened.total_failures, 2U);
  EXPECT_GE(opened.open_transitions, 1U);

  // 恢复后端并等待熔断半开/关闭，新请求应恢复正常。
  RunOnBackend([&] { cluster_->SetFault(0, StoreFault::kNone); });
  ASSERT_TRUE(WaitUntil([&] {
    return FirstBreakerSnapshot().state != CircuitState::kOpen;
  }, 3000));
  ExpectBulk(conn.Execute({"GET", "alpha"}), "v1");
  EXPECT_EQ(FirstBreakerSnapshot().state, CircuitState::kClosed);

  // 传输 IOError 断开连接同样触发熔断，写请求返回 -ERR 且不污染数据。
  RunOnBackend([&] {
    cluster_->SetFault(0, StoreFault::kTransportIOError);
  });
  // 同上：兼容熔断拒绝与原始 IOError 两种标准 RESP 错误文本。
  const auto io_response = conn.Execute({"SET", "alpha", "v2"});
  ExpectError(io_response);
  ASSERT_TRUE(io_response.has_value());
  EXPECT_TRUE(
      io_response->text.find("熔断中") != std::string::npos ||
      io_response->text.find("injected transport io error") !=
          std::string::npos)
      << io_response->text;
  WaitForIdle();
  const CircuitBreakerSnapshot reopened = FirstBreakerSnapshot();
  EXPECT_GE(reopened.total_failures, 4U);
  EXPECT_GE(reopened.open_transitions, 2U);

  RunOnBackend([&] { cluster_->SetFault(0, StoreFault::kNone); });
  ASSERT_TRUE(WaitUntil([&] {
    return FirstBreakerSnapshot().state != CircuitState::kOpen;
  }, 3000));
  ExpectBulk(conn.Execute({"GET", "alpha"}), "v1");
  ExpectSimple(conn.Execute({"SET", "alpha", "v2"}), "OK");
  ExpectBulk(conn.Execute({"GET", "alpha"}), "v2");
  WaitForIdle();
  server_->Stop();
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
}

// 场景 b：旧 Epoch 返回 NotLeader 并分裂 Region，GET/SET/SCAN 透明收敛。
TEST_F(FaultInjectionTest, EpochStaleRegionSplitRetriesAndConverges) {
  KvBackendClientOptions options;
  options.rpc_timeout_ms = 1000;
  options.max_attempts = 4;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 4;
  options.circuit_breaker.failure_threshold = 3;
  options.circuit_breaker.open_duration_ms = 50;
  ASSERT_TRUE(InitBackend(3, options));
  RunOnBackend([&] {
    cluster_->SetRoutes({MakeRoute("", "", 0, 100, 1)});
  });
  ASSERT_TRUE(StartProxyServer());

  RespConnection conn(ConnectTo(server_->Port()));
  ASSERT_GE(conn.fd(), 0);
  ExpectSimple(conn.Execute({"SET", "a1", "va"}), "OK");
  ExpectSimple(conn.Execute({"SET", "m1", "vm"}), "OK");
  ExpectSimple(conn.Execute({"SET", "z1", "vz"}), "OK");

  // 模拟分裂：数据迁移到两个新 Store，旧 Store 持续拒绝陈旧 Epoch。
  RunOnBackend([&] {
    cluster_->SplitRawData(0, "m", 1, 2);
    cluster_->SetRejectNotLeader(0, true, "epoch stale: region split");
    cluster_->SetRoutes({
        MakeRoute("", "m", 1, 200, 2),
        MakeRoute("m", "", 2, 201, 2),
    });
  });

  // 首个 SCAN 命中旧路由 -> NotLeader -> 刷新分裂路由后跨 Region 完整返回。
  const auto first_scan = conn.Execute({"SCAN", "", "", "10"});
  ASSERT_TRUE(first_scan.has_value());
  ASSERT_EQ(first_scan->type, RespType::kArray);
  ASSERT_EQ(first_scan->elements.size(), 3U);
  EXPECT_EQ(first_scan->elements[0].text, "a1");
  EXPECT_EQ(first_scan->elements[1].text, "m1");
  EXPECT_EQ(first_scan->elements[2].text, "z1");
  EXPECT_GE(cluster_->NotLeaderRejections(0), 1U);

  // GET/SET 路由到新分片并读取完整正确数据。
  ExpectBulk(conn.Execute({"GET", "a1"}), "va");
  ExpectBulk(conn.Execute({"GET", "z1"}), "vz");
  ExpectSimple(conn.Execute({"SET", "b2", "vb"}), "OK");
  ExpectSimple(conn.Execute({"SET", "y2", "vy"}), "OK");
  ExpectBulk(conn.Execute({"GET", "b2"}), "vb");
  ExpectBulk(conn.Execute({"GET", "m1"}), "vm");
  ExpectBulk(conn.Execute({"GET", "y2"}), "vy");

  const auto second_scan = conn.Execute({"SCAN", "", "", "10"});
  ASSERT_TRUE(second_scan.has_value());
  ASSERT_EQ(second_scan->type, RespType::kArray);
  ASSERT_EQ(second_scan->elements.size(), 5U);
  EXPECT_EQ(second_scan->elements[0].text, "a1");
  EXPECT_EQ(second_scan->elements[1].text, "b2");
  EXPECT_EQ(second_scan->elements[2].text, "m1");
  EXPECT_EQ(second_scan->elements[3].text, "y2");
  EXPECT_EQ(second_scan->elements[4].text, "z1");

  RegionSnapshotPage page;
  ASSERT_TRUE(WaitUntil([&] {
    page = region_cache_->GetRegionSnapshots(0, 10);
    return page.total_regions == 2;
  }));
  ASSERT_EQ(page.regions.size(), 2U);
  EXPECT_EQ(page.regions[0].region_id, 200U);
  EXPECT_EQ(page.regions[0].start_key, "");
  EXPECT_EQ(page.regions[0].end_key, "m");
  EXPECT_EQ(page.regions[0].epoch_version, 2U);
  EXPECT_EQ(page.regions[0].epoch_conf_ver, 2U);
  EXPECT_EQ(page.regions[1].region_id, 201U);
  EXPECT_EQ(page.regions[1].start_key, "m");
  EXPECT_EQ(page.regions[1].end_key, "");
  EXPECT_EQ(page.regions[1].epoch_version, 2U);

  bool data_ok = false;
  RunOnBackend([&] {
    const std::optional<std::string> left_b2 = cluster_->GetRaw(1, "b2");
    const std::optional<std::string> right_y2 = cluster_->GetRaw(2, "y2");
    data_ok = left_b2.has_value() && *left_b2 == "vb" &&
              right_y2.has_value() && *right_y2 == "vy" &&
              !cluster_->GetRaw(0, "b2").has_value() &&
              !cluster_->GetRaw(0, "y2").has_value();
  });
  EXPECT_TRUE(data_ok);
  WaitForIdle();
  server_->Stop();
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
}

// 场景 c：真实事务路径触发 MVCC 锁解析（补提交/过期回滚/活跃冲突）。
TEST_F(FaultInjectionTest, LockConflictResolutionThroughTransactions) {
  KvBackendClientOptions options;
  options.rpc_timeout_ms = 1000;
  options.max_attempts = 4;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 4;
  options.circuit_breaker.failure_threshold = 4;
  options.circuit_breaker.open_duration_ms = 50;
  ASSERT_TRUE(InitBackend(1, options));
  RunOnBackend([&] {
    cluster_->SetRoutes({MakeRoute("", "", 0, 400, 1)});
    // 已提交的事务：主键 Write 存在，Secondary 仅残留 Lock 与 Data。
    cluster_->PutWriteRecord(0, "primary-key", 100, 150,
                             MvccOperation::kPut);
    cluster_->PutDataRecord(0, "secondary-key", 100, "resolved-value");
    cluster_->PutLockRecord(0, "secondary-key", "primary-key", 100, 3000,
                            std::numeric_limits<uint64_t>::max());
  });
  ASSERT_TRUE(StartProxyServer());

  RespConnection conn(ConnectTo(server_->Port()));
  ASSERT_GE(conn.fd(), 0);

  // 子场景 1：读到悬挂锁，LockResolver 补提交并返回正确值。
  const LockResolverStatsSnapshot before_forward =
      lock_resolver_->GetStatsSnapshot();
  ExpectSimple(conn.Execute({"BEGIN"}), "OK");
  ExpectSimple(conn.Execute({"GET", "secondary-key"}), "QUEUED");
  ExpectSimple(conn.Execute({"SET", "txn-key", "new-value"}), "QUEUED");
  const auto commit_one = conn.Execute({"COMMIT"});
  ASSERT_TRUE(commit_one.has_value());
  ASSERT_EQ(commit_one->type, RespType::kArray);
  ASSERT_EQ(commit_one->elements.size(), 2U);
  ASSERT_EQ(commit_one->elements[0].type, RespType::kBulkString);
  EXPECT_EQ(commit_one->elements[0].text, "resolved-value");
  ASSERT_EQ(commit_one->elements[1].type, RespType::kSimpleString);
  EXPECT_EQ(commit_one->elements[1].text, "OK");
  const LockResolverStatsSnapshot after_forward =
      lock_resolver_->GetStatsSnapshot();
  EXPECT_GT(after_forward.roll_forwards, before_forward.roll_forwards);
  EXPECT_GT(after_forward.resolve_attempts, before_forward.resolve_attempts);

  bool forward_lock_removed = false;
  bool forward_write_committed = false;
  RunOnBackend([&] {
    forward_lock_removed = !cluster_->HasLock(0, "secondary-key");
    StatusOr<std::string> write_key =
        EncodeWriteKey("secondary-key", 150);
    forward_write_committed =
        write_key.ok() &&
        cluster_->GetRaw(0, write_key.value()).has_value();
  });
  EXPECT_TRUE(forward_lock_removed);
  EXPECT_TRUE(forward_write_committed);

  // 新事务应读到刚才提交的 txn-key。
  ExpectSimple(conn.Execute({"BEGIN"}), "OK");
  ExpectSimple(conn.Execute({"GET", "txn-key"}), "QUEUED");
  const auto read_one = conn.Execute({"COMMIT"});
  ASSERT_TRUE(read_one.has_value());
  ASSERT_EQ(read_one->type, RespType::kArray);
  ASSERT_EQ(read_one->elements.size(), 1U);
  ASSERT_EQ(read_one->elements[0].type, RespType::kBulkString);
  EXPECT_EQ(read_one->elements[0].text, "new-value");

  // 子场景 2：预置过期 Primary Lock，Prewrite 冲突后由 LockResolver 回滚。
  RunOnBackend([&] {
    cluster_->PutLockRecord(0, "rollback-key", "rollback-key", 90, 3000, 1);
  });
  const LockResolverStatsSnapshot before_rollback =
      lock_resolver_->GetStatsSnapshot();
  ExpectSimple(conn.Execute({"BEGIN"}), "OK");
  ExpectSimple(conn.Execute({"SET", "rollback-key", "fresh"}), "QUEUED");
  const auto commit_two = conn.Execute({"COMMIT"});
  ASSERT_TRUE(commit_two.has_value());
  ASSERT_EQ(commit_two->type, RespType::kArray);
  ASSERT_EQ(commit_two->elements.size(), 1U);
  ASSERT_EQ(commit_two->elements[0].type, RespType::kSimpleString);
  EXPECT_EQ(commit_two->elements[0].text, "OK");
  const LockResolverStatsSnapshot after_rollback =
      lock_resolver_->GetStatsSnapshot();
  EXPECT_GT(after_rollback.roll_backs, before_rollback.roll_backs);
  bool rollback_lock_cleared = false;
  RunOnBackend([&] {
    rollback_lock_cleared = !cluster_->HasLock(0, "rollback-key");
  });
  EXPECT_TRUE(rollback_lock_cleared);

  ExpectSimple(conn.Execute({"BEGIN"}), "OK");
  ExpectSimple(conn.Execute({"GET", "rollback-key"}), "QUEUED");
  const auto read_two = conn.Execute({"COMMIT"});
  ASSERT_TRUE(read_two.has_value());
  ASSERT_EQ(read_two->type, RespType::kArray);
  ASSERT_EQ(read_two->elements.size(), 1U);
  ASSERT_EQ(read_two->elements[0].type, RespType::kBulkString);
  EXPECT_EQ(read_two->elements[0].text, "fresh");

  // 子场景 3：未过期活跃锁导致清晰错误，且不破坏原锁、不遗留挂起协程。
  RunOnBackend([&] {
    const uint64_t never_expire =
        std::numeric_limits<uint64_t>::max();
    cluster_->PutLockRecord(0, "active-owner", "active-owner", 80, 3000,
                            never_expire);
    cluster_->PutLockRecord(0, "active-key", "active-owner", 80, 3000,
                            never_expire);
  });
  const LockResolverStatsSnapshot before_conflict =
      lock_resolver_->GetStatsSnapshot();
  ExpectSimple(conn.Execute({"BEGIN"}), "OK");
  ExpectSimple(conn.Execute({"SET", "active-key", "blocked"}), "QUEUED");
  ExpectError(conn.Execute({"COMMIT"}), "事务锁尚未过期");
  const LockResolverStatsSnapshot after_conflict =
      lock_resolver_->GetStatsSnapshot();
  EXPECT_GT(after_conflict.lock_conflicts, before_conflict.lock_conflicts);
  bool active_lock_kept = false;
  bool active_owner_intact = false;
  RunOnBackend([&] {
    active_lock_kept = cluster_->HasLock(0, "active-key");
    StatusOr<std::string> owner_lock_key =
        EncodeLockKey("active-owner");
    auto owner_raw = owner_lock_key.ok()
                         ? cluster_->GetRaw(0, owner_lock_key.value())
                         : std::nullopt;
    if (owner_raw.has_value()) {
      StatusOr<MvccLockRecord> record =
          DecodeLockValue(owner_raw.value());
      active_owner_intact =
          record.ok() && record.value().primary_key == "active-owner" &&
          record.value().start_ts == 80;
    }
  });
  EXPECT_TRUE(active_lock_kept);
  EXPECT_TRUE(active_owner_intact);
  WaitForIdle();
  ExpectSimple(conn.Execute({"PING"}), "PONG");
  server_->Stop();
  EXPECT_EQ(server_->InFlightTaskCount(), 0U);
  EXPECT_EQ(server_->ActiveSessionCount(), 0U);
}

// 场景 d：前端骤断 + 延迟在途请求 + 四步停机交错，重复多轮起停。
TEST_F(FaultInjectionTest, AbruptDisconnectAndStopInterleaveAcrossRounds) {
  KvBackendClientOptions options;
  options.rpc_timeout_ms = 1000;
  options.max_attempts = 4;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 4;
  options.circuit_breaker.failure_threshold = 4;
  options.circuit_breaker.open_duration_ms = 50;
  ASSERT_TRUE(InitBackend(1, options));
  RunOnBackend([&] {
    cluster_->SetRoutes({MakeRoute("", "", 0, 500, 1)});
    cluster_->SetDelay(0, 150);
  });

  constexpr int kRounds = 4;
  constexpr int kClients = 6;
  for (int round = 0; round < kRounds; ++round) {
    ASSERT_TRUE(StartProxyServer()) << "round " << round;
    const uint16_t port = server_->Port();
    const uint64_t served_before = cluster_->TotalServed();

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    int ready_clients = 0;
    bool release = false;
    std::atomic<int> connect_failures{0};
    std::atomic<int> write_failures{0};

    std::vector<std::thread> clients;
    clients.reserve(kClients);
    // 作用域退出时兜底放行并回收线程，避免断言提前返回导致 terminate。
    struct ClientJoinGuard {
      std::vector<std::thread>& clients;
      std::mutex& gate_mutex;
      std::condition_variable& gate_cv;
      bool& release;

      void Release() {
        {
          std::lock_guard<std::mutex> lock(gate_mutex);
          release = true;
        }
        gate_cv.notify_all();
      }

      void JoinAll() {
        for (std::thread& client : clients) {
          if (client.joinable()) {
            client.join();
          }
        }
      }

      ~ClientJoinGuard() {
        Release();
        JoinAll();
      }
    } client_guard{clients, gate_mutex, gate_cv, release};
    for (int index = 0; index < kClients; ++index) {
      clients.emplace_back([&, index] {
        const int fd = ConnectTo(port);
        if (fd < 0) {
          connect_failures.fetch_add(1, std::memory_order_relaxed);
        } else {
          std::string pipeline;
          pipeline += MakeRespCommand({"PING"});
          pipeline += MakeRespCommand({"GET", "hot"});
          pipeline += MakeRespCommand({"SET", "hot", "value"});
          pipeline += MakeRespCommand({"GET", "hot"});
          if (!WriteAll(fd, pipeline)) {
            write_failures.fetch_add(1, std::memory_order_relaxed);
          }
        }
        {
          std::unique_lock<std::mutex> lock(gate_mutex);
          ++ready_clients;
          gate_cv.notify_all();
          gate_cv.wait(lock, [&] { return release; });
        }
        if (fd >= 0) {
          // 一半连接以 RST 骤断，一半优雅关闭，制造停机与断连竞争。
          if ((index + round) % 2 == 0) {
            linger option{};
            option.l_onoff = 1;
            option.l_linger = 0;
            ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &option,
                         sizeof(option));
          }
          ::close(fd);
        }
      });
    }

    {
      std::unique_lock<std::mutex> lock(gate_mutex);
      ASSERT_TRUE(gate_cv.wait_for(
          lock, std::chrono::seconds(5),
          [&] { return ready_clients == kClients; }));
    }

    // 等待所有 Session 的首个延迟 KV 请求已进入 Mock 后端。
    const bool reached = WaitUntil([&] {
      return cluster_->TotalServed() >=
             served_before + static_cast<uint64_t>(kClients);
    });
    const std::size_t in_flight_before_stop =
        server_->InFlightTaskCount();
    EXPECT_TRUE(reached) << "round " << round;
    EXPECT_GE(in_flight_before_stop, 1U) << "round " << round;

    // 同时释放客户端骤断并与 Stop 触发四步停机交错。
    client_guard.Release();
    server_->Stop();
    client_guard.JoinAll();

    EXPECT_EQ(connect_failures.load(std::memory_order_relaxed), 0)
        << "round " << round;
    EXPECT_EQ(write_failures.load(std::memory_order_relaxed), 0)
        << "round " << round;
    EXPECT_EQ(server_->InFlightTaskCount(), 0U) << "round " << round;
    EXPECT_EQ(server_->ActiveSessionCount(), 0U) << "round " << round;
    // Stop 幂等，重复调用仍无残留任务。
    server_->Stop();
    EXPECT_EQ(server_->InFlightTaskCount(), 0U);
    EXPECT_EQ(server_->ActiveSessionCount(), 0U);
    server_.reset();
  }
}

}  // namespace
}  // namespace raftproxy
