#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pd.pb.h"
#include "rpc_kv.pb.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/kv_methods.h"
#include "raftkv/rpc/rpc_server.h"
#include "raftpd/common/pd_methods.h"
#include "raftproxy/coro/when_all.h"
#include "raftproxy/query/kvql_executor.h"
#include "raftproxy/query/kvql_parser.h"
#include "raftproxy/route/pd_client.h"
#include "raftproxy/route/region_cache.h"
#include "raftproxy/server/scatter_gather.h"
#include "raftproxy/storage_client/kv_backend_client.h"

namespace raftproxy {
namespace {

struct MockRoute;

using RoutesPtr = std::shared_ptr<std::vector<MockRoute>>;

struct MockRoute {
  std::string start_key;
  std::string end_key;
  std::string address;
  uint64_t region_id = 0;
  uint64_t epoch_conf_ver = 1;
  uint64_t epoch_version = 1;
  uint64_t store_id = 0;
};

struct MockStoreState {
  std::map<std::string, std::string> values;
  std::function<bool(std::string_view, bool, std::string*)> reject;
  std::function<void(bool)> on_served;
};

std::string Endpoint(uint16_t port) {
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

KvBackendClientOptions MakeBackendOptions() {
  KvBackendClientOptions options;
  options.rpc_timeout_ms = 1000;
  options.max_attempts = 6;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 8;
  options.circuit_breaker.failure_threshold = 4;
  options.circuit_breaker.open_duration_ms = 50;
  return options;
}

std::string KeyWithPrefix(char prefix, std::size_t index,
                          std::size_t width) {
  std::string suffix = std::to_string(index);
  if (suffix.size() < width) {
    suffix.insert(0, width - suffix.size(), '0');
  }
  return std::string(1, prefix) + suffix;
}

std::string Bytes(std::initializer_list<unsigned char> bytes) {
  std::string result;
  for (unsigned char byte : bytes) {
    result.push_back(static_cast<char>(byte));
  }
  return result;
}

raftkv::Status RegisterStoreHandlers(
    raftkv::RpcServer* server,
    const std::shared_ptr<MockStoreState>& state) {
  raftkv::Status status = server->RegisterMethod(
      raftkv::kKvGetRpcMethod,
      [state](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvGetRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument(
                   "invalid get request"),
               nullptr);
          return;
        }

        raftkv::proto::KvGetResponse response;
        std::string reject_message;
        if (state->reject &&
            state->reject(request.key(), true, &reject_message)) {
          response.set_status(
              raftkv::proto::STATUS_CODE_NOT_LEADER);
          response.set_message(reject_message);
          done(raftkv::Status::OK(), &response);
          return;
        }

        const auto iterator = state->values.find(request.key());
        if (iterator == state->values.end()) {
          response.set_status(
              raftkv::proto::STATUS_CODE_NOT_FOUND);
        } else {
          response.set_status(raftkv::proto::STATUS_CODE_OK);
          response.set_value(iterator->second);
        }
        if (state->on_served) {
          state->on_served(true);
        }
        done(raftkv::Status::OK(), &response);
      });
  if (!status.ok()) {
    return status;
  }

  return server->RegisterMethod(
      raftkv::kKvScanRpcMethod,
      [state](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvScanRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument(
                   "invalid scan request"),
               nullptr);
          return;
        }

        raftkv::proto::KvScanResponse response;
        std::string reject_message;
        if (state->reject &&
            state->reject(request.start_key(), false,
                          &reject_message)) {
          response.set_status(
              raftkv::proto::STATUS_CODE_NOT_LEADER);
          response.set_message(reject_message);
          done(raftkv::Status::OK(), &response);
          return;
        }

        response.set_status(raftkv::proto::STATUS_CODE_OK);
        auto iterator = state->values.lower_bound(request.start_key());
        std::size_t added = 0;
        while (iterator != state->values.end()) {
          if (!request.end_key().empty() &&
              iterator->first >= request.end_key()) {
            break;
          }
          if (added == request.limit()) {
            response.set_has_more(true);
            break;
          }
          raftkv::proto::KvEntry* entry = response.add_entries();
          entry->set_key(iterator->first);
          entry->set_value(iterator->second);
          ++added;
          ++iterator;
        }
        if (state->on_served) {
          state->on_served(false);
        }
        done(raftkv::Status::OK(), &response);
      });
}

raftkv::Status RegisterPdHandler(
    raftkv::RpcServer* server, RoutesPtr routes) {
  return server->RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [routes](const raftkv::RpcFrame& frame,
               raftkv::RpcReplyCallback done) {
        raftpd::proto::GetRegionRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument(
                   "invalid region request"),
               nullptr);
          return;
        }

        for (const MockRoute& route : *routes) {
          const std::string& key = request.key();
          if (route.start_key <= key &&
              (route.end_key.empty() || key < route.end_key)) {
            raftpd::proto::GetRegionResponse response;
            auto* region = response.mutable_region();
            region->set_id(route.region_id);
            region->set_start_key(route.start_key);
            region->set_end_key(route.end_key);
            region->mutable_epoch()->set_conf_ver(
                route.epoch_conf_ver);
            region->mutable_epoch()->set_version(
                route.epoch_version);
            response.mutable_leader()->set_id(7);
            response.mutable_leader()->set_store_id(route.store_id);
            response.mutable_leader_store()->set_id(route.store_id);
            response.mutable_leader_store()->set_address(
                route.address);
            done(raftkv::Status::OK(), &response);
            return;
          }
        }

        raftpd::proto::GetRegionResponse response;
        response.set_error("NotFound: no matching region");
        done(raftkv::Status::OK(), &response);
      });
}

// 固定分片的 Mock 集群：每个 Store 仅持有落入自身 Region 的数据。
class StaticShardCluster {
 public:
  StaticShardCluster(raftkv::EventLoop* loop,
                     std::vector<std::string> starts,
                     std::vector<std::string> ends)
      : pd_server_(loop, "kvql-static-pd", 0),
        routes_(std::make_shared<std::vector<MockRoute>>()),
        starts_(std::move(starts)),
        ends_(std::move(ends)) {
    for (std::size_t index = 0; index < starts_.size(); ++index) {
      servers_.push_back(std::make_unique<raftkv::RpcServer>(
          loop, "kvql-static-store-" + std::to_string(index), 0));
      states_.push_back(std::make_shared<MockStoreState>());
    }
  }

  ~StaticShardCluster() {
    pd_server_.Stop();
    for (auto& server : servers_) {
      server->Stop();
    }
  }

  bool Start() {
    for (std::size_t index = 0; index < servers_.size(); ++index) {
      if (!RegisterStoreHandlers(
              servers_[index].get(), states_[index]).ok()) {
        return false;
      }
    }
    if (!RegisterPdHandler(&pd_server_, routes_).ok() ||
        !pd_server_.Start().ok()) {
      return false;
    }
    for (auto& server : servers_) {
      if (!server->Start().ok()) {
        return false;
      }
    }

    for (std::size_t index = 0; index < servers_.size(); ++index) {
      routes_->push_back(MockRoute{
          starts_[index], ends_[index],
          Endpoint(servers_[index]->Port()),
          41 + index, 1, 1, 9 + index});
    }
    return true;
  }

  void Put(const std::string& key, const std::string& value) {
    for (std::size_t index = 0; index < routes_->size(); ++index) {
      const MockRoute& route = (*routes_)[index];
      if (route.start_key <= key &&
          (route.end_key.empty() || key < route.end_key)) {
        states_[index]->values[key] = value;
        return;
      }
    }
    ADD_FAILURE() << "Key 未落入任何 Region: " << key;
  }

  uint16_t pd_port() const { return pd_server_.Port(); }

 private:
  raftkv::RpcServer pd_server_;
  RoutesPtr routes_;
  std::vector<std::string> starts_;
  std::vector<std::string> ends_;
  std::vector<std::unique_ptr<raftkv::RpcServer>> servers_;
  std::vector<std::shared_ptr<MockStoreState>> states_;
};

enum class HotSpotRole : std::size_t {
  kOldLeader = 0,
  kNewLeader = 1,
  kLeft = 2,
  kRight = 3,
};

constexpr std::size_t kHotSpotStoreCount = 4;
constexpr std::size_t kHotKeyCount = 30;
constexpr std::size_t kPhaseServeThreshold = 4;

enum class HotSpotPhase {
  kInitial,
  kLeaderSwitched,
  kSplit,
};

// 热点集群共享状态。非原子字段（routes/addresses/phase/served_in_phase）
// 依赖 PD 与各 Store 均运行于同一 EventLoop（io_threads=0）这一不变量，
// 回调间不会跨线程并发访问。
struct HotSpotShared {
  RoutesPtr routes;
  std::vector<std::string> addresses;
  HotSpotPhase phase = HotSpotPhase::kInitial;
  std::size_t served_in_phase = 0;
  std::atomic<int> leader_switches{0};
  std::atomic<int> splits{0};
  std::atomic<int> stale_rejections{0};
  std::atomic<int> served_requests{0};
};

std::string HotKey(std::size_t index) {
  return KeyWithPrefix('h', index, 3).replace(0, 1, "hot:");
}

std::string HotValue(const std::string& key) {
  return "value:" + key;
}

// 模拟陈旧 Leader/Region Epoch 拒绝：旧 Leader 在切换后持续返回 NotLeader，
// 分裂前的新 Leader 在分裂后返回带 epoch stale 信息的 NotLeader。
bool ShouldRejectHot(HotSpotShared* shared, HotSpotRole role,
                     std::string* message) {
  bool reject = false;
  switch (role) {
    case HotSpotRole::kOldLeader:
      if (shared->phase != HotSpotPhase::kInitial) {
        reject = true;
        *message = "epoch stale: leader moved";
      }
      break;
    case HotSpotRole::kNewLeader:
      if (shared->phase == HotSpotPhase::kSplit) {
        reject = true;
        *message = "epoch stale: region split";
      } else if (shared->phase == HotSpotPhase::kInitial) {
        reject = true;
        *message = "not leader";
      }
      break;
    case HotSpotRole::kLeft:
    case HotSpotRole::kRight:
      if (shared->phase != HotSpotPhase::kSplit) {
        reject = true;
        *message = "not leader";
      }
      break;
  }
  if (reject) {
    shared->stale_rejections.fetch_add(1);
  }
  return reject;
}

// 按服务计数推进路由状态：先切换 Leader，再将热点 Region 分裂为两个。
void AdvanceHotRoute(HotSpotShared* shared, HotSpotRole role) {
  if (role == HotSpotRole::kOldLeader &&
      shared->phase == HotSpotPhase::kInitial) {
    if (++shared->served_in_phase < kPhaseServeThreshold) {
      return;
    }
    shared->served_in_phase = 0;
    shared->phase = HotSpotPhase::kLeaderSwitched;
    shared->routes->clear();
    shared->routes->push_back(MockRoute{
        "hot:", "hot;", shared->addresses[1],
        100, 1, 2, 60});
    shared->leader_switches.fetch_add(1);
    return;
  }
  if (role == HotSpotRole::kNewLeader &&
      shared->phase == HotSpotPhase::kLeaderSwitched) {
    if (++shared->served_in_phase < kPhaseServeThreshold) {
      return;
    }
    shared->served_in_phase = 0;
    shared->phase = HotSpotPhase::kSplit;
    shared->routes->clear();
    shared->routes->push_back(MockRoute{
        "hot:", "hot:010", shared->addresses[2],
        101, 1, 3, 61});
    shared->routes->push_back(MockRoute{
        "hot:010", "hot;", shared->addresses[3],
        102, 1, 3, 62});
    shared->splits.fetch_add(1);
  }
}

class HotSpotCluster {
 public:
  explicit HotSpotCluster(raftkv::EventLoop* loop)
      : pd_server_(loop, "kvql-hotspot-pd", 0),
        shared_(std::make_shared<HotSpotShared>()) {
    shared_->routes = std::make_shared<std::vector<MockRoute>>();
    shared_->addresses.resize(kHotSpotStoreCount);
    for (std::size_t index = 0; index < kHotSpotStoreCount; ++index) {
      servers_.push_back(std::make_unique<raftkv::RpcServer>(
          loop, "kvql-hotspot-store-" + std::to_string(index), 0));
      states_.push_back(std::make_shared<MockStoreState>());
    }
  }

  ~HotSpotCluster() {
    pd_server_.Stop();
    for (auto& server : servers_) {
      server->Stop();
    }
  }

  bool Start() {
    for (std::size_t index = 0; index < kHotKeyCount; ++index) {
      const std::string key = HotKey(index);
      const std::string value = HotValue(key);
      states_[0]->values[key] = value;
      states_[1]->values[key] = value;
      // 分裂边界 hot:010：左半区持有 hot:000..hot:009。
      if (key < "hot:010") {
        states_[2]->values[key] = value;
      } else {
        states_[3]->values[key] = value;
      }
    }

    const auto shared = shared_;
    for (std::size_t index = 0; index < kHotSpotStoreCount; ++index) {
      const HotSpotRole role = static_cast<HotSpotRole>(index);
      states_[index]->reject =
          [shared, role](std::string_view, bool, std::string* message) {
            return ShouldRejectHot(shared.get(), role, message);
          };
      states_[index]->on_served = [shared, role](bool) {
        shared->served_requests.fetch_add(1);
        AdvanceHotRoute(shared.get(), role);
      };
      if (!RegisterStoreHandlers(
              servers_[index].get(), states_[index]).ok()) {
        return false;
      }
    }
    if (!RegisterPdHandler(&pd_server_, shared_->routes).ok() ||
        !pd_server_.Start().ok()) {
      return false;
    }
    for (auto& server : servers_) {
      if (!server->Start().ok()) {
        return false;
      }
    }
    for (std::size_t index = 0; index < kHotSpotStoreCount; ++index) {
      shared_->addresses[index] =
          Endpoint(servers_[index]->Port());
    }
    shared_->routes->push_back(MockRoute{
        "hot:", "hot;", shared_->addresses[0],
        100, 1, 1, 59});
    return true;
  }

  uint16_t pd_port() const { return pd_server_.Port(); }

  const std::shared_ptr<HotSpotShared>& shared() const {
    return shared_;
  }

 private:
  raftkv::RpcServer pd_server_;
  std::shared_ptr<HotSpotShared> shared_;
  std::vector<std::unique_ptr<raftkv::RpcServer>> servers_;
  std::vector<std::shared_ptr<MockStoreState>> states_;
};

struct QueryRequest {
  KvqlExecutor* executor = nullptr;
  std::string query;
};

Task<void> RunQueryBatch(
    raftkv::EventLoop* loop,
    std::vector<QueryRequest> requests,
    std::vector<std::optional<StatusOr<KvqlResult>>>* results,
    bool* exception) {
  results->resize(requests.size());
  for (std::size_t index = 0; index < requests.size(); ++index) {
    try {
      (*results)[index].emplace(
          co_await requests[index].executor->Execute(
              requests[index].query));
    } catch (...) {
      *exception = true;
    }
  }
  loop->Quit();
}

std::vector<StatusOr<KvqlResult>> RunQueries(
    raftkv::EventLoop* loop, std::vector<QueryRequest> requests) {
  std::vector<std::optional<StatusOr<KvqlResult>>> raw;
  bool exception = false;
  auto driver = DriveTask(RunQueryBatch(
      loop, std::move(requests), &raw, &exception));
  loop->QueueInLoop([&driver] { driver.Resume(); });
  bool timed_out = false;
  loop->RunAfter(10000, [loop, &timed_out] {
    timed_out = true;
    loop->Quit();
  });
  loop->Loop();

  EXPECT_FALSE(timed_out);
  EXPECT_FALSE(exception);
  std::vector<StatusOr<KvqlResult>> results;
  results.reserve(raw.size());
  for (auto& item : raw) {
    if (item.has_value()) {
      results.push_back(std::move(*item));
    } else {
      results.push_back(raftkv::Status::IOError(
          timed_out ? "KVQL 测试超时" : "KVQL 测试缺少结果"));
    }
  }
  return results;
}

// 驱动单个 ExecuteStatement 任务直至完成。
Task<void> AwaitStatementTask(
    raftkv::EventLoop* loop,
    Task<StatusOr<KvqlResult>> task,
    std::optional<StatusOr<KvqlResult>>* result,
    bool* exception) {
  try {
    result->emplace(co_await std::move(task));
  } catch (...) {
    *exception = true;
  }
  loop->Quit();
}

StatusOr<KvqlResult> RunStatementTask(
    raftkv::EventLoop* loop,
    Task<StatusOr<KvqlResult>> task) {
  std::optional<StatusOr<KvqlResult>> raw;
  bool exception = false;
  auto driver = DriveTask(AwaitStatementTask(
      loop, std::move(task), &raw, &exception));
  loop->QueueInLoop([&driver] { driver.Resume(); });
  bool timed_out = false;
  loop->RunAfter(10000, [loop, &timed_out] {
    timed_out = true;
    loop->Quit();
  });
  loop->Loop();
  EXPECT_FALSE(timed_out);
  EXPECT_FALSE(exception);
  if (raw.has_value()) {
    return std::move(*raw);
  }
  return raftkv::Status::IOError(
      timed_out ? "KVQL 语句测试超时" : "KVQL 语句测试缺少结果");
}

bool ValidHotScan(const KvqlResult& result) {
  if (result.entries.size() != kHotKeyCount) {
    return false;
  }
  for (std::size_t index = 0; index < kHotKeyCount; ++index) {
    const std::string key = HotKey(index);
    if (result.entries[index].key != key ||
        result.entries[index].value != HotValue(key)) {
      return false;
    }
  }
  return true;
}

struct HotSpotWorkerResult {
  int failures = 0;
  std::string first_error;
};

Task<HotSpotWorkerResult> HotSpotWorker(KvqlExecutor* executor,
                                        std::size_t worker_index,
                                        std::size_t iterations) {
  HotSpotWorkerResult result;
  const std::string key =
      worker_index % 2 == 0 ? "hot:003" : "hot:017";
  const std::string get_query = "GET '" + key + "'";
  const auto record_failure = [&result](std::string message) {
    ++result.failures;
    if (result.first_error.empty()) {
      result.first_error = std::move(message);
    }
  };
  for (std::size_t round = 0; round < iterations; ++round) {
    StatusOr<KvqlResult> get_result =
        co_await executor->Execute(get_query);
    if (!get_result.ok()) {
      record_failure("GET failed: " + get_result.status().ToString());
    } else if (get_result.value().entries.size() != 1 ||
               get_result.value().entries[0].key != key ||
               get_result.value().entries[0].value != HotValue(key)) {
      record_failure("GET returned unexpected entries");
    }
    StatusOr<KvqlResult> scan_result = co_await executor->Execute(
        "SCAN 'hot:' LIMIT 100");
    if (!scan_result.ok()) {
      record_failure("SCAN failed: " +
                     scan_result.status().ToString());
    } else if (!ValidHotScan(scan_result.value())) {
      record_failure("SCAN returned unexpected entries");
    }
  }
  co_return result;
}

Task<void> RunHotSpotWorkers(
    raftkv::EventLoop* loop,
    KvqlExecutor* executor,
    std::size_t worker_count,
    std::size_t iterations,
    std::vector<HotSpotWorkerResult>* failures) {
  std::vector<Task<HotSpotWorkerResult>> tasks;
  tasks.reserve(worker_count);
  for (std::size_t index = 0; index < worker_count; ++index) {
    tasks.push_back(HotSpotWorker(executor, index, iterations));
  }
  std::vector<HotSpotWorkerResult> results =
      co_await WhenAll(std::move(tasks));
  *failures = std::move(results);
  loop->Quit();
}

const std::vector<std::string> kPrefixStarts = {
    "", "p017", "p034", "p051", "p068", "p085"};
const std::vector<std::string> kPrefixEnds = {
    "p017", "p034", "p051", "p068", "p085", ""};

void PopulatePrefixKeys(StaticShardCluster* cluster) {
  for (std::size_t index = 0; index < 100; ++index) {
    const std::string key = KeyWithPrefix('p', index, 3);
    cluster->Put(key, "value:" + key);
  }
}

TEST(KvqlExecutorTest, GetHitsMissesAndRejectsInvalidSql) {
  raftkv::EventLoop loop;
  StaticShardCluster cluster(&loop, {
      "", "p017", "p034", "p051", "p068", "p085"},
      {"p017", "p034", "p051", "p068", "p085", ""});
  ASSERT_TRUE(cluster.Start());
  cluster.Put("p042", "value:p042");

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  ScatterGather scatter(&backend);
  KvqlExecutor executor(&backend, &scatter);

  std::vector<StatusOr<KvqlResult>> results = RunQueries(
      &loop,
      {{&executor, "GET 'p042'"},
       {&executor, "GET 'p042-missing'"},
       {&executor, "GET 'p042"}});
  ASSERT_EQ(results.size(), 3U);

  ASSERT_TRUE(results[0].ok())
      << results[0].status().ToString();
  ASSERT_EQ(results[0].value().entries.size(), 1U);
  EXPECT_EQ(results[0].value().entries[0].key, "p042");
  EXPECT_EQ(results[0].value().entries[0].value, "value:p042");

  ASSERT_TRUE(results[1].ok())
      << results[1].status().ToString();
  EXPECT_TRUE(results[1].value().entries.empty());

  ASSERT_FALSE(results[2].ok());
  EXPECT_EQ(results[2].status().code(),
            raftkv::Code::kInvalidArgument);

  EXPECT_THROW(KvqlExecutor(nullptr, &scatter),
               std::invalid_argument);
  EXPECT_THROW(KvqlExecutor(&backend, nullptr),
               std::invalid_argument);
}

TEST(KvqlExecutorTest, ScanPrefixSpansRegionsAndHonorsLimit) {
  raftkv::EventLoop loop;
  StaticShardCluster cluster(
      &loop, kPrefixStarts, kPrefixEnds);
  ASSERT_TRUE(cluster.Start());
  PopulatePrefixKeys(&cluster);
  cluster.Put("\xff\xff", "v-all-ff");

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  ScatterGather scatter(&backend);
  KvqlExecutor executor(&backend, &scatter);

  std::vector<StatusOr<KvqlResult>> results = RunQueries(
      &loop,
      {{&executor, "SCAN 'p' LIMIT 1000"},
       {&executor, "SCAN 'p' LIMIT 23"}});
  ASSERT_EQ(results.size(), 2U);
  StatusOr<KvqlResult>& full = results[0];
  ASSERT_TRUE(full.ok()) << full.status().ToString();
  const std::vector<KvKeyValue>& entries = full.value().entries;
  ASSERT_EQ(entries.size(), 100U);
  for (std::size_t index = 0; index < entries.size(); ++index) {
    const std::string key = KeyWithPrefix('p', index, 3);
    EXPECT_EQ(entries[index].key, key);
    EXPECT_EQ(entries[index].value, "value:" + key);
    if (index > 0) {
      EXPECT_LT(entries[index - 1].key, entries[index].key);
    }
  }

  StatusOr<KvqlResult>& limited = results[1];
  ASSERT_TRUE(limited.ok()) << limited.status().ToString();
  ASSERT_EQ(limited.value().entries.size(), 23U);
  EXPECT_EQ(limited.value().entries.front().key, "p000");
  EXPECT_EQ(limited.value().entries.back().key, "p022");
  EXPECT_EQ(limited.value().entries.back().value, "value:p022");
}

TEST(KvqlExecutorTest, ScanPrefixWithHighBytesDoesNotWrap) {
  raftkv::EventLoop loop;
  StaticShardCluster cluster(
      &loop, kPrefixStarts, kPrefixEnds);
  ASSERT_TRUE(cluster.Start());
  PopulatePrefixKeys(&cluster);
  cluster.Put(Bytes({0xff, 0x00}), "ff00");
  cluster.Put(Bytes({0xff, 0xfe, 0x00}), "fffe00");
  cluster.Put(Bytes({0xff, 0xff}), "ffff");
  cluster.Put(Bytes({0xff, 0xff, 0x00}), "ffff00");
  cluster.Put(Bytes({0xff, 0xff, 0xff}), "ffffff");
  cluster.Put(Bytes({0xff, 0xff, 0xff, 0xfe}), "fffffffffe");
  cluster.Put(Bytes({0xfe, 0xff, 0x00}), "feff00");
  cluster.Put(Bytes({0xfe, 0xff, 0xff}), "feffff");

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  ScatterGather scatter(&backend);
  KvqlExecutor executor(&backend, &scatter);

  // 末字节为 0xFF 的前缀：右边界进位为 \xFF，不越界卷入 \xFF... Key。
  std::string feff_query = "SCAN '";
  feff_query += Bytes({0xfe, 0xff});
  feff_query += "' LIMIT 100";
  // 全 0xFF 前缀：右边界为空（无上界），不得回绕到低位 Key。
  std::string all_ff_query = "SCAN '";
  all_ff_query += Bytes({0xff, 0xff});
  all_ff_query += "' LIMIT 100";

  // 防御性前缀校验：无上界场景下后端返回非前缀 Key 时立即停止。
  bool saw_empty_end = false;
  ScatterGather custom_scatter(
      nullptr,
      [&saw_empty_end](std::string_view, std::string_view end_key,
                       std::size_t)
          -> Task<StatusOr<KvScanResult>> {
        saw_empty_end = end_key.empty();
        KvScanResult page;
        page.status = KvResponseStatus::kOk;
        page.entries.push_back(KvEntry{"aaa", "bad"});
        page.entries.push_back(
            KvEntry{Bytes({0xff, 0xff}), "good"});
        co_return page;
      });
  KvqlExecutor custom_executor(&backend, &custom_scatter);

  std::vector<StatusOr<KvqlResult>> results = RunQueries(
      &loop,
      {{&executor, feff_query},
       {&executor, all_ff_query},
       {&custom_executor, all_ff_query}});
  ASSERT_EQ(results.size(), 3U);
  StatusOr<KvqlResult>& feff_result = results[0];
  ASSERT_TRUE(feff_result.ok()) << feff_result.status().ToString();
  const std::vector<KvKeyValue>& feff_entries =
      feff_result.value().entries;
  ASSERT_EQ(feff_entries.size(), 2U);
  EXPECT_EQ(feff_entries[0].key, Bytes({0xfe, 0xff, 0x00}));
  EXPECT_EQ(feff_entries[0].value, "feff00");
  EXPECT_EQ(feff_entries[1].key, Bytes({0xfe, 0xff, 0xff}));
  EXPECT_EQ(feff_entries[1].value, "feffff");

  StatusOr<KvqlResult>& all_ff_result = results[1];
  ASSERT_TRUE(all_ff_result.ok())
      << all_ff_result.status().ToString();
  const std::vector<KvKeyValue>& all_ff_entries =
      all_ff_result.value().entries;
  ASSERT_EQ(all_ff_entries.size(), 4U);
  const std::vector<std::pair<std::string, std::string>> expected = {
      {Bytes({0xff, 0xff}), "ffff"},
      {Bytes({0xff, 0xff, 0x00}), "ffff00"},
      {Bytes({0xff, 0xff, 0xff}), "ffffff"},
      {Bytes({0xff, 0xff, 0xff, 0xfe}), "fffffffffe"},
  };
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(all_ff_entries[index].key, expected[index].first);
    EXPECT_EQ(all_ff_entries[index].value, expected[index].second);
  }

  StatusOr<KvqlResult>& filtered = results[2];
  ASSERT_TRUE(filtered.ok()) << filtered.status().ToString();
  EXPECT_TRUE(saw_empty_end);
  EXPECT_TRUE(filtered.value().entries.empty());
}

TEST(KvqlExecutorTest, SelectBetweenSpansRegionsWithPreciseBounds) {
  raftkv::EventLoop loop;
  StaticShardCluster cluster(
      &loop, kPrefixStarts, kPrefixEnds);
  ASSERT_TRUE(cluster.Start());
  PopulatePrefixKeys(&cluster);

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  ScatterGather scatter(&backend);
  KvqlExecutor executor(&backend, &scatter);

  std::vector<StatusOr<KvqlResult>> results = RunQueries(
      &loop,
      {{&executor,
        "SELECT key, value FROM kv WHERE key BETWEEN 'p010' AND "
        "'p080'"},
       {&executor,
        "SELECT key, value FROM kv WHERE key BETWEEN 'p010' AND "
        "'p080' LIMIT 17"},
       {&executor,
        "SELECT key, value FROM kv WHERE key BETWEEN 'p080' AND "
        "'p010'"}});
  ASSERT_EQ(results.size(), 3U);

  StatusOr<KvqlResult>& ranged = results[0];
  ASSERT_TRUE(ranged.ok()) << ranged.status().ToString();
  std::vector<KvKeyValue> expected;
  for (std::size_t index = 10; index < 80; ++index) {
    const std::string key = KeyWithPrefix('p', index, 3);
    expected.push_back(KvKeyValue{key, "value:" + key});
  }
  const std::vector<KvKeyValue>& entries = ranged.value().entries;
  ASSERT_EQ(entries.size(), expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(entries[index].key, expected[index].key);
    EXPECT_EQ(entries[index].value, expected[index].value);
  }
  EXPECT_EQ(entries.front().key, "p010");
  EXPECT_EQ(entries.back().key, "p079");

  StatusOr<KvqlResult>& limited = results[1];
  ASSERT_TRUE(limited.ok()) << limited.status().ToString();
  ASSERT_EQ(limited.value().entries.size(), 17U);
  EXPECT_EQ(limited.value().entries.front().key, "p010");
  EXPECT_EQ(limited.value().entries.back().key, "p026");

  StatusOr<KvqlResult>& invalid = results[2];
  ASSERT_FALSE(invalid.ok());
  EXPECT_EQ(invalid.status().code(),
            raftkv::Code::kInvalidArgument);
}

TEST(KvqlExecutorTest, SelectDefaultLimitCapsAtDefaultScanLimit) {
  raftkv::EventLoop loop;
  StaticShardCluster cluster(&loop, {""}, {""});
  ASSERT_TRUE(cluster.Start());
  for (std::size_t index = 0; index < 1050; ++index) {
    const std::string key = KeyWithPrefix('d', index, 4);
    cluster.Put(key, "value:" + key);
  }

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  ScatterGather scatter(&backend);
  KvqlExecutor executor(&backend, &scatter);

  std::vector<StatusOr<KvqlResult>> results = RunQueries(
      &loop,
      {{&executor,
        "SELECT key, value FROM kv WHERE key BETWEEN 'd' AND 'e'"}});
  ASSERT_EQ(results.size(), 1U);
  StatusOr<KvqlResult>& result = results[0];
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  const std::vector<KvKeyValue>& entries = result.value().entries;
  ASSERT_EQ(entries.size(), kDefaultKvqlScanLimit);
  EXPECT_EQ(entries.front().key, "d0000");
  EXPECT_EQ(entries.front().value, "value:d0000");
  EXPECT_EQ(entries.back().key, "d0999");
  EXPECT_EQ(entries.back().value, "value:d0999");
}

TEST(KvqlExecutorTest, ExecuteStatementRejectsInvalidStatements) {
  raftkv::EventLoop loop;
  StaticShardCluster cluster(&loop, {""}, {""});
  ASSERT_TRUE(cluster.Start());

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  ScatterGather scatter(&backend);
  KvqlExecutor executor(&backend, &scatter);

  const auto expect_invalid = [&loop, &executor](KvqlStatement statement) {
    StatusOr<KvqlResult> result = RunStatementTask(
        &loop, executor.ExecuteStatement(std::move(statement)));
    EXPECT_FALSE(result.ok());
    if (!result.ok()) {
      EXPECT_EQ(result.status().code(),
                raftkv::Code::kInvalidArgument)
          << result.status().ToString();
    }
  };

  // GET 空 key。
  KvqlStatement statement;
  statement.type = KvqlStatementType::kGet;
  expect_invalid(statement);

  // SCAN 空前缀、limit==0、limit 超上限。
  statement = KvqlStatement{};
  statement.type = KvqlStatementType::kScan;
  statement.limit = 10;
  expect_invalid(statement);
  statement.key = "p";
  statement.limit = 0;
  expect_invalid(statement);
  statement.limit = kMaxKvqlScanLimit + 1;
  expect_invalid(statement);

  // SELECT 空 start、空 end、start==end、start>end、limit 非法。
  statement = KvqlStatement{};
  statement.type = KvqlStatementType::kSelect;
  statement.end_key = "p999";
  statement.limit = 10;
  expect_invalid(statement);
  statement.key = "p000";
  statement.end_key.clear();
  expect_invalid(statement);
  statement.end_key = "p000";
  expect_invalid(statement);
  statement.key = "p100";
  expect_invalid(statement);
  statement.key = "p000";
  statement.end_key = "p999";
  statement.limit = 0;
  expect_invalid(statement);
  statement.limit = kMaxKvqlScanLimit + 1;
  expect_invalid(statement);

  // 非法语句类型枚举值。
  statement = KvqlStatement{};
  statement.type = static_cast<KvqlStatementType>(99);
  statement.key = "p000";
  statement.limit = 10;
  expect_invalid(statement);
}

TEST(KvqlExecutorTest, LazyExecuteStatementKeepsTemporaryStatementAlive) {
  raftkv::EventLoop loop;
  StaticShardCluster cluster(&loop, {""}, {""});
  ASSERT_TRUE(cluster.Start());
  const std::string key(64, 'k');
  cluster.Put(key, "value:k");

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  ScatterGather scatter(&backend);
  KvqlExecutor executor(&backend, &scatter);

  // 临时 KvqlStatement 传入惰性 Task 后立即销毁，恢复后仍须安全读取。
  std::optional<Task<StatusOr<KvqlResult>>> lazy;
  {
    KvqlStatement temporary;
    temporary.type = KvqlStatementType::kGet;
    temporary.key = key;
    lazy.emplace(executor.ExecuteStatement(std::move(temporary)));
  }

  StatusOr<KvqlResult> result =
      RunStatementTask(&loop, std::move(*lazy));
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  ASSERT_EQ(result.value().entries.size(), 1U);
  EXPECT_EQ(result.value().entries[0].key, key);
  EXPECT_EQ(result.value().entries[0].value, "value:k");
}

TEST(KvqlAndHotspotTest,
     HotspotConcurrentQueriesRefreshRouteOnLeaderSwitchAndSplit) {
  raftkv::EventLoop loop;
  HotSpotCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  ScatterGather scatter(&backend);
  KvqlExecutor executor(&backend, &scatter);

  constexpr std::size_t kWorkerCount = 6;
  constexpr std::size_t kIterations = 6;
  std::vector<HotSpotWorkerResult> failures;
  bool timed_out = false;
  auto driver = DriveTask(RunHotSpotWorkers(
      &loop, &executor, kWorkerCount, kIterations, &failures));
  loop.QueueInLoop([&driver] { driver.Resume(); });
  loop.RunAfter(20000, [&loop, &timed_out] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();

  ASSERT_FALSE(timed_out);
  ASSERT_EQ(failures.size(), kWorkerCount);
  int total_failures = 0;
  for (const HotSpotWorkerResult& result : failures) {
    total_failures += result.failures;
    EXPECT_EQ(result.failures, 0) << result.first_error;
  }
  EXPECT_EQ(total_failures, 0);
  EXPECT_EQ(cluster.shared()->leader_switches.load(), 1);
  EXPECT_EQ(cluster.shared()->splits.load(), 1);
  EXPECT_GT(cluster.shared()->stale_rejections.load(), 0);

  // 路由缓存应收敛到分裂后的两个 Region 及各自新 Leader。
  const RegionSnapshotPage page =
      cache.GetRegionSnapshots(0, 100);
  ASSERT_EQ(page.total_regions, 2U);
  ASSERT_EQ(page.regions.size(), 2U);
  EXPECT_EQ(page.regions[0].region_id, 101U);
  EXPECT_EQ(page.regions[0].start_key, "hot:");
  EXPECT_EQ(page.regions[0].end_key, "hot:010");
  EXPECT_EQ(page.regions[0].leader_address,
            cluster.shared()->addresses[2]);
  EXPECT_EQ(page.regions[1].region_id, 102U);
  EXPECT_EQ(page.regions[1].start_key, "hot:010");
  EXPECT_EQ(page.regions[1].end_key, "hot;");
  EXPECT_EQ(page.regions[1].leader_address,
            cluster.shared()->addresses[3]);
}

}  // namespace
}  // namespace raftproxy
