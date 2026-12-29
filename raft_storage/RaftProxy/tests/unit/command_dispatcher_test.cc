#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pd.pb.h"
#include "rpc_kv.pb.h"
#include "raftkv/net/buffer.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/kv_methods.h"
#include "raftkv/rpc/rpc_server.h"
#include "raftpd/common/pd_methods.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/route/pd_client.h"
#include "raftproxy/route/region_cache.h"
#include "raftproxy/server/command_dispatcher.h"
#include "raftproxy/storage_client/kv_backend_client.h"

namespace raftproxy {
namespace {

struct MockRoute {
  std::string start_key;
  std::string end_key;
  std::string address;
  uint64_t region_id = 0;
  uint64_t store_id = 0;
};

struct MockStoreState {
  std::map<std::string, std::string> values;
  std::size_t get_count = 0;
  std::size_t put_count = 0;
  std::size_t delete_count = 0;
  std::size_t scan_count = 0;
  std::size_t max_scan_limit = 0;
  raftkv::proto::StatusCode forced_get_status =
      raftkv::proto::STATUS_CODE_OK;
  std::string forced_get_message;
  raftkv::proto::StatusCode forced_scan_status =
      raftkv::proto::STATUS_CODE_OK;
  std::string forced_scan_message;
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
  options.max_attempts = 3;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 4;
  options.circuit_breaker.failure_threshold = 2;
  options.circuit_breaker.open_duration_ms = 20;
  return options;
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

        ++state->get_count;
        raftkv::proto::KvGetResponse response;
        if (state->forced_get_status !=
            raftkv::proto::STATUS_CODE_OK) {
          response.set_status(state->forced_get_status);
          response.set_message(state->forced_get_message);
        } else {
          const auto iterator = state->values.find(request.key());
          if (iterator == state->values.end()) {
            response.set_status(
                raftkv::proto::STATUS_CODE_NOT_FOUND);
          } else {
            response.set_status(
                raftkv::proto::STATUS_CODE_OK);
            response.set_value(iterator->second);
          }
        }
        done(raftkv::Status::OK(), &response);
      });
  if (!status.ok()) {
    return status;
  }

  status = server->RegisterMethod(
      raftkv::kKvPutRpcMethod,
      [state](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvPutRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument(
                   "invalid put request"),
               nullptr);
          return;
        }

        ++state->put_count;
        state->values[request.key()] = request.value();
        raftkv::proto::KvPutResponse response;
        response.set_status(raftkv::proto::STATUS_CODE_OK);
        done(raftkv::Status::OK(), &response);
      });
  if (!status.ok()) {
    return status;
  }

  status = server->RegisterMethod(
      raftkv::kKvDeleteRpcMethod,
      [state](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvDeleteRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument(
                   "invalid delete request"),
               nullptr);
          return;
        }

        ++state->delete_count;
        state->values.erase(request.key());
        raftkv::proto::KvDeleteResponse response;
        response.set_status(raftkv::proto::STATUS_CODE_OK);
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

        ++state->scan_count;
        const std::size_t request_limit =
            static_cast<std::size_t>(request.limit());
        if (request_limit > state->max_scan_limit) {
          state->max_scan_limit = request_limit;
        }

        raftkv::proto::KvScanResponse response;
        if (state->forced_scan_status !=
            raftkv::proto::STATUS_CODE_OK) {
          response.set_status(state->forced_scan_status);
          response.set_message(state->forced_scan_message);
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
        done(raftkv::Status::OK(), &response);
      });
}

raftkv::Status RegisterPdHandler(
    raftkv::RpcServer* server,
    const std::shared_ptr<std::vector<MockRoute>>& routes) {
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

        const std::string& key = request.key();
        for (const MockRoute& route : *routes) {
          const bool in_range =
              route.start_key <= key &&
              (route.end_key.empty() || key < route.end_key);
          if (!in_range) {
            continue;
          }

          raftpd::proto::GetRegionResponse response;
          auto* region = response.mutable_region();
          region->set_id(route.region_id);
          region->set_start_key(route.start_key);
          region->set_end_key(route.end_key);
          region->mutable_epoch()->set_conf_ver(1);
          region->mutable_epoch()->set_version(1);
          response.mutable_leader()->set_id(7);
          response.mutable_leader()->set_store_id(route.store_id);
          response.mutable_leader_store()->set_id(route.store_id);
          response.mutable_leader_store()->set_address(route.address);
          done(raftkv::Status::OK(), &response);
          return;
        }

        raftpd::proto::GetRegionResponse response;
        response.set_error("NotFound: no matching region");
        done(raftkv::Status::OK(), &response);
      });
}

class ThreeShardCluster {
 public:
  explicit ThreeShardCluster(raftkv::EventLoop* loop)
      : shard0_server_(loop, "dispatcher-shard-0", 0),
        shard1_server_(loop, "dispatcher-shard-1", 0),
        shard2_server_(loop, "dispatcher-shard-2", 0),
        pd_server_(loop, "dispatcher-pd", 0),
        shard0_(std::make_shared<MockStoreState>()),
        shard1_(std::make_shared<MockStoreState>()),
        shard2_(std::make_shared<MockStoreState>()),
        routes_(std::make_shared<std::vector<MockRoute>>()) {}

  ~ThreeShardCluster() {
    pd_server_.Stop();
    shard2_server_.Stop();
    shard1_server_.Stop();
    shard0_server_.Stop();
  }

  bool Start() {
    if (!RegisterStoreHandlers(&shard0_server_, shard0_).ok() ||
        !RegisterStoreHandlers(&shard1_server_, shard1_).ok() ||
        !RegisterStoreHandlers(&shard2_server_, shard2_).ok() ||
        !RegisterPdHandler(&pd_server_, routes_).ok()) {
      return false;
    }
    if (!shard0_server_.Start().ok() ||
        !shard1_server_.Start().ok() ||
        !shard2_server_.Start().ok() ||
        !pd_server_.Start().ok()) {
      return false;
    }

    routes_->push_back(MockRoute{
        "", "m", Endpoint(shard0_server_.Port()), 41, 9});
    routes_->push_back(MockRoute{
        "m", "t", Endpoint(shard1_server_.Port()), 42, 10});
    routes_->push_back(MockRoute{
        "t", "", Endpoint(shard2_server_.Port()), 43, 11});
    return true;
  }

  uint16_t pd_port() const { return pd_server_.Port(); }
  const std::shared_ptr<MockStoreState>& shard0() const {
    return shard0_;
  }
  const std::shared_ptr<MockStoreState>& shard1() const {
    return shard1_;
  }
  const std::shared_ptr<MockStoreState>& shard2() const {
    return shard2_;
  }

 private:
  raftkv::RpcServer shard0_server_;
  raftkv::RpcServer shard1_server_;
  raftkv::RpcServer shard2_server_;
  raftkv::RpcServer pd_server_;
  std::shared_ptr<MockStoreState> shard0_;
  std::shared_ptr<MockStoreState> shard1_;
  std::shared_ptr<MockStoreState> shard2_;
  std::shared_ptr<std::vector<MockRoute>> routes_;
};

RespValue StringValue(std::string text) {
  RespValue value;
  value.type = RespType::kBulkString;
  value.text = std::move(text);
  return value;
}

RespValue Command(std::vector<std::string> arguments) {
  RespValue command;
  command.type = RespType::kArray;
  for (std::string& argument : arguments) {
    command.elements.push_back(StringValue(std::move(argument)));
  }
  return command;
}

std::string EncodeToString(const RespValue& value) {
  raftkv::Buffer output;
  Encode(value, &output);
  return output.RetrieveAllAsString();
}

struct CommandBatchSummary {
  std::vector<std::string> responses;
  bool exception = false;
};

Task<void> RunCommands(
    raftkv::EventLoop* loop,
    CommandDispatcher* dispatcher,
    std::vector<RespValue> commands,
    CommandBatchSummary* summary) {
  try {
    summary->responses.reserve(commands.size());
    for (const RespValue& command : commands) {
      summary->responses.push_back(
          EncodeToString(co_await dispatcher->Execute(command)));
    }
  } catch (...) {
    summary->exception = true;
  }
  loop->Quit();
}

void StartDriver(raftkv::EventLoop* loop,
                 Task<void> task,
                 bool* timed_out,
                 uint64_t timeout_ms = 5000) {
  auto driver = DriveTask(std::move(task));
  loop->QueueInLoop([&driver] { driver.Resume(); });
  loop->RunAfter(timeout_ms, [loop, timed_out] {
    *timed_out = true;
    loop->Quit();
  });
  loop->Loop();
}

struct RScanTraversalResult {
  std::vector<std::string> keys;
  std::vector<std::string> cursors;
  std::vector<std::size_t> page_sizes;
  std::vector<std::string> encoded_pages;
  bool exception = false;
  bool bad_response = false;
};

std::string HexOf(std::string_view data) {
  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string result;
  result.reserve(data.size() * 2);
  for (const char character : data) {
    const unsigned char byte = static_cast<unsigned char>(character);
    result.push_back(kHexDigits[byte >> 4]);
    result.push_back(kHexDigits[byte & 0x0FU]);
  }
  return result;
}

Task<void> RunRScanTraversal(
    raftkv::EventLoop* loop,
    CommandDispatcher* dispatcher,
    std::string cursor,
    std::vector<std::string> options,
    std::size_t max_pages,
    RScanTraversalResult* result) {
  try {
    for (std::size_t page = 0; page < max_pages; ++page) {
      std::vector<std::string> arguments;
      arguments.push_back("RSCAN");
      arguments.push_back(cursor);
      for (const std::string& option : options) {
        arguments.push_back(option);
      }
      RespValue response = co_await dispatcher->Execute(
          Command(std::move(arguments)));
      result->encoded_pages.push_back(EncodeToString(response));
      if (response.type != RespType::kArray ||
          response.elements.size() != 2 ||
          response.elements[0].type != RespType::kBulkString ||
          response.elements[1].type != RespType::kArray) {
        result->bad_response = true;
        break;
      }
      cursor = response.elements[0].text;
      result->cursors.push_back(cursor);
      result->page_sizes.push_back(
          response.elements[1].elements.size());
      for (const RespValue& item : response.elements[1].elements) {
        if (item.type != RespType::kBulkString) {
          result->bad_response = true;
        } else {
          result->keys.push_back(item.text);
        }
      }
      if (cursor == "0") {
        break;
      }
    }
  } catch (...) {
    result->exception = true;
  }
  loop->Quit();
}

// 仅用于诊断命令测试，不访问真实后端。
struct DiagnosticFixture {
  explicit DiagnosticFixture(raftkv::EventLoop* loop)
      : pd_client(loop, MakePdOptions("127.0.0.1:1")),
        cache(loop, &pd_client),
        backend(loop, &cache, MakeBackendOptions()),
        dispatcher(&backend) {}

  PdClient pd_client;
  RegionCache cache;
  KvBackendClient backend;
  CommandDispatcher dispatcher;
};

TEST(CommandDispatcherTest, RoutesSetGetAcrossThreeShards) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  std::vector<RespValue> commands;
  commands.push_back(Command({"SET", "alpha", "v0"}));
  commands.push_back(Command({"GET", "alpha"}));
  commands.push_back(Command({"SET", "middle", "v1"}));
  commands.push_back(Command({"GET", "middle"}));
  commands.push_back(Command({"SET", "zulu", "v2"}));
  commands.push_back(Command({"GET", "zulu"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop, RunCommands(&loop, &dispatcher, std::move(commands),
                         &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 6U);
  EXPECT_EQ(summary.responses[0], "+OK\r\n");
  EXPECT_EQ(summary.responses[1], "$2\r\nv0\r\n");
  EXPECT_EQ(summary.responses[2], "+OK\r\n");
  EXPECT_EQ(summary.responses[3], "$2\r\nv1\r\n");
  EXPECT_EQ(summary.responses[4], "+OK\r\n");
  EXPECT_EQ(summary.responses[5], "$2\r\nv2\r\n");
  EXPECT_EQ(cluster.shard0()->values.at("alpha"), "v0");
  EXPECT_EQ(cluster.shard1()->values.at("middle"), "v1");
  EXPECT_EQ(cluster.shard2()->values.at("zulu"), "v2");
  EXPECT_EQ(cluster.shard0()->put_count, 1U);
  EXPECT_EQ(cluster.shard1()->put_count, 1U);
  EXPECT_EQ(cluster.shard2()->put_count, 1U);
}

TEST(CommandDispatcherTest, DeletesKeyAndReturnsNullAfterRemoval) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  std::vector<RespValue> commands;
  commands.push_back(Command({"SET", "alpha", "value"}));
  commands.push_back(Command({"DEL", "alpha"}));
  commands.push_back(Command({"GET", "alpha"}));
  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop, RunCommands(&loop, &dispatcher, std::move(commands),
                         &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 3U);
  EXPECT_EQ(summary.responses[0], "+OK\r\n");
  EXPECT_EQ(summary.responses[1], ":1\r\n");
  EXPECT_EQ(summary.responses[2], "$-1\r\n");
  EXPECT_EQ(cluster.shard0()->delete_count, 1U);
  EXPECT_TRUE(cluster.shard0()->values.empty());
}

TEST(CommandDispatcherTest, AcceptsLowercaseAndBinarySafeValue) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  const std::string binary_value("a\0b\r\n", 5);
  std::vector<RespValue> commands;
  commands.push_back(Command({"set", "alpha", binary_value}));
  commands.push_back(Command({"get", "alpha"}));
  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop, RunCommands(&loop, &dispatcher, std::move(commands),
                         &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 2U);
  EXPECT_EQ(summary.responses[0], "+OK\r\n");
  EXPECT_EQ(summary.responses[1], EncodeToString(StringValue(binary_value)));
  EXPECT_EQ(cluster.shard0()->values.at("alpha"), binary_value);
}

TEST(CommandDispatcherTest, ReturnsProtocolArityAndUnknownErrors) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  RespValue not_array;
  not_array.type = RespType::kInteger;
  not_array.integer = 1;

  RespValue empty_array;
  empty_array.type = RespType::kArray;

  RespValue null_argument = Command({"GET", "placeholder"});
  null_argument.elements[1] = RespValue{};

  std::vector<RespValue> commands;
  commands.push_back(Command({"FOO", "alpha"}));
  commands.push_back(Command({"GET"}));
  commands.push_back(Command({"SET", "alpha"}));
  commands.push_back(Command({"DEL", "alpha", "extra"}));
  commands.push_back(std::move(not_array));
  commands.push_back(std::move(empty_array));
  commands.push_back(std::move(null_argument));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop, RunCommands(&loop, &dispatcher, std::move(commands),
                         &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 7U);
  EXPECT_EQ(summary.responses[0],
            "-ERR unknown command 'FOO'\r\n");
  EXPECT_EQ(summary.responses[1],
            "-ERR wrong number of arguments for 'GET' command\r\n");
  EXPECT_EQ(summary.responses[2],
            "-ERR wrong number of arguments for 'SET' command\r\n");
  EXPECT_EQ(summary.responses[3],
            "-ERR wrong number of arguments for 'DEL' command\r\n");
  EXPECT_EQ(summary.responses[4],
            "-ERR Protocol error: expected a non-empty command array\r\n");
  EXPECT_EQ(summary.responses[5],
            "-ERR Protocol error: expected a non-empty command array\r\n");
  EXPECT_EQ(summary.responses[6],
            "-ERR Protocol error: command arguments must be strings\r\n");
  EXPECT_EQ(cluster.shard0()->get_count, 0U);
  EXPECT_EQ(cluster.shard0()->put_count, 0U);
  EXPECT_EQ(cluster.shard0()->delete_count, 0U);
}

TEST(CommandDispatcherTest, ConvertsBackendErrorToSingleLineRespError) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());
  cluster.shard0()->forced_get_status =
      raftkv::proto::STATUS_CODE_INTERNAL;
  cluster.shard0()->forced_get_message = "backend\r\nfailure";

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  std::vector<RespValue> commands;
  commands.push_back(Command({"GET", "alpha"}));
  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop, RunCommands(&loop, &dispatcher, std::move(commands),
                         &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 1U);
  EXPECT_EQ(summary.responses[0], "-ERR backend  failure\r\n");
}

TEST(CommandDispatcherTest, DispatchesMGetMSetAndScan) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  std::vector<RespValue> commands;
  commands.push_back(Command(
      {"MSET", "alpha", "v0", "middle", "v1", "zulu", "v2"}));
  commands.push_back(Command(
      {"MGET", "alpha", "missing", "middle", "zulu"}));
  commands.push_back(Command({"SCAN", "", "", "2"}));
  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop, RunCommands(&loop, &dispatcher, std::move(commands),
                         &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 3U);
  EXPECT_EQ(summary.responses[0], "+OK\r\n");
  EXPECT_EQ(
      summary.responses[1],
      "*4\r\n"
      "$2\r\nv0\r\n"
      "$-1\r\n"
      "$2\r\nv1\r\n"
      "$2\r\nv2\r\n");
  EXPECT_EQ(
      summary.responses[2],
      "*2\r\n"
      "$5\r\nalpha\r\n"
      "$6\r\nmiddle\r\n");
}

TEST(CommandDispatcherTest, PingHandlesArgsAndBinaryEcho) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);
  const std::string binary("a\0b\r\n", 5);

  std::vector<RespValue> commands;
  commands.push_back(Command({"PING"}));
  commands.push_back(Command({"ping", "hello"}));
  commands.push_back(Command({"PING", binary}));
  commands.push_back(Command({"PING", "a", "b"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 4U);
  EXPECT_EQ(summary.responses[0], "+PONG\r\n");
  EXPECT_EQ(summary.responses[1], "$5\r\nhello\r\n");
  EXPECT_EQ(summary.responses[2], EncodeToString(StringValue(binary)));
  EXPECT_EQ(summary.responses[3],
            "-ERR wrong number of arguments for 'PING' command\r\n");
}

TEST(CommandDispatcherTest, InfoFallsBackToDefaultSections) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);

  std::vector<RespValue> commands;
  commands.push_back(Command({"INFO"}));
  commands.push_back(Command({"info", "server"}));
  commands.push_back(Command({"INFO", "CLIENTS"}));
  commands.push_back(Command({"INFO", "stats"}));
  commands.push_back(Command({"INFO", "unknown"}));
  commands.push_back(Command({"INFO", "server", "extra"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 6U);
  EXPECT_EQ(summary.responses[0],
            EncodeToString(StringValue(
                "# Server\r\nraftproxy_version:0.1.0\r\n"
                "# Clients\r\nconnected_clients:0\r\n"
                "# Stats\r\ntotal_commands_processed:0\r\n")));
  EXPECT_EQ(summary.responses[1],
            EncodeToString(StringValue(
                "# Server\r\nraftproxy_version:0.1.0\r\n")));
  EXPECT_EQ(summary.responses[2],
            EncodeToString(StringValue(
                "# Clients\r\nconnected_clients:0\r\n")));
  EXPECT_EQ(summary.responses[3],
            EncodeToString(StringValue(
                "# Stats\r\ntotal_commands_processed:0\r\n")));
  EXPECT_EQ(summary.responses[4],
            "-ERR unknown INFO section 'unknown'\r\n");
  EXPECT_EQ(summary.responses[5],
            "-ERR wrong number of arguments for 'INFO' command\r\n");
}

TEST(CommandDispatcherTest, InfoUsesProviderAndFiltersSections) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);
  const std::string info_text =
      "# Server\r\nraftproxy_version:9.9.9\r\n"
      "# Clients\r\nconnected_clients:3\r\n"
      "# Stats\r\ntotal_commands_processed:7\r\n";
  fixture.dispatcher.SetDiagnosticsProvider(DiagnosticsProvider{
      [info_text] { return info_text; }, nullptr});

  std::vector<RespValue> commands;
  commands.push_back(Command({"INFO"}));
  commands.push_back(Command({"INFO", "all"}));
  commands.push_back(Command({"INFO", "default"}));
  commands.push_back(Command({"INFO", "everything"}));
  commands.push_back(Command({"INFO", "SeRvEr"}));
  commands.push_back(Command({"INFO", "clients"}));
  commands.push_back(Command({"INFO", "stats"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 7U);
  const std::string full = EncodeToString(StringValue(info_text));
  EXPECT_EQ(summary.responses[0], full);
  EXPECT_EQ(summary.responses[1], full);
  EXPECT_EQ(summary.responses[2], full);
  EXPECT_EQ(summary.responses[3], full);
  EXPECT_EQ(summary.responses[4],
            EncodeToString(StringValue(
                "# Server\r\nraftproxy_version:9.9.9\r\n")));
  EXPECT_EQ(summary.responses[5],
            EncodeToString(StringValue(
                "# Clients\r\nconnected_clients:3\r\n")));
  EXPECT_EQ(summary.responses[6],
            EncodeToString(StringValue(
                "# Stats\r\ntotal_commands_processed:7\r\n")));
}

TEST(CommandDispatcherTest, InfoSectionFilterHandlesEdgeCases) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);
  const std::string raw_text =
      "# Server\nv1\n"
      "# ServerExtra\nx\n"
      "# Server\nv2\n"
      "# Stats\nno_newline_tail";
  fixture.dispatcher.SetDiagnosticsProvider(DiagnosticsProvider{
      [raw_text] { return raw_text; }, nullptr});

  std::vector<RespValue> commands;
  commands.push_back(Command({"INFO", "SERVER"}));
  commands.push_back(Command({"INFO", "CLIENTS"}));
  commands.push_back(Command({"INFO", "STATS"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 3U);
  EXPECT_EQ(summary.responses[0],
            EncodeToString(StringValue(
                "# Server\nv1\n"
                "# Server\nv2\n")));
  EXPECT_EQ(summary.responses[1],
            EncodeToString(StringValue("")));
  EXPECT_EQ(summary.responses[2],
            EncodeToString(StringValue(
                "# Stats\nno_newline_tail")));
}

TEST(CommandDispatcherTest, InfoAndClientArgsSanitizeInjection) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);

  std::vector<RespValue> commands;
  commands.push_back(Command({"INFO", "bad\r\n# Stats"}));
  commands.push_back(Command({"CLIENT", "FOO\r\nBAR"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 2U);
  EXPECT_EQ(summary.responses[0],
            "-ERR unknown INFO section 'bad  # Stats'\r\n");
  EXPECT_EQ(summary.responses[1],
            "-ERR unknown subcommand 'FOO  BAR' for 'CLIENT'\r\n");
}

TEST(CommandDispatcherTest, InfoProviderExceptionConvertsToError) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);
  fixture.dispatcher.SetDiagnosticsProvider(DiagnosticsProvider{
      []() -> std::string {
        throw std::runtime_error("boom\r\nline");
      },
      nullptr});

  std::vector<RespValue> commands;
  commands.push_back(Command({"INFO"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 1U);
  EXPECT_EQ(summary.responses[0],
            "-ERR command execution failed: boom  line\r\n");
}

TEST(CommandDispatcherTest, ClientListDelegatesAndValidates) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);

  std::vector<RespValue> first_commands;
  first_commands.push_back(Command({"CLIENT", "LIST"}));
  first_commands.push_back(Command({"CLIENT"}));
  first_commands.push_back(Command({"CLIENT", "LIST", "extra"}));
  first_commands.push_back(Command({"CLIENT", "FOO"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(first_commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 4U);
  EXPECT_EQ(summary.responses[0], "$0\r\n\r\n");
  EXPECT_EQ(summary.responses[1],
            "-ERR wrong number of arguments for 'CLIENT' command\r\n");
  EXPECT_EQ(summary.responses[2],
            "-ERR wrong number of arguments for 'CLIENT LIST' command\r\n");
  EXPECT_EQ(summary.responses[3],
            "-ERR unknown subcommand 'FOO' for 'CLIENT'\r\n");

  raftkv::EventLoop second_loop;
  DiagnosticFixture second_fixture(&second_loop);
  const std::string client_list = "id=1 name=c1 cmds=2\n";
  second_fixture.dispatcher.SetDiagnosticsProvider(
      DiagnosticsProvider{
          nullptr,
          [client_list] { return client_list; }});

  std::vector<RespValue> second_commands;
  second_commands.push_back(Command({"client", "list"}));

  CommandBatchSummary second_summary;
  bool second_timed_out = false;
  StartDriver(
      &second_loop,
      RunCommands(&second_loop, &second_fixture.dispatcher,
                  std::move(second_commands), &second_summary),
      &second_timed_out);

  ASSERT_FALSE(second_timed_out);
  ASSERT_FALSE(second_summary.exception);
  ASSERT_EQ(second_summary.responses.size(), 1U);
  EXPECT_EQ(second_summary.responses[0],
            EncodeToString(StringValue(client_list)));
}

TEST(CommandDispatcherTest, ClientListProviderExceptionConvertsToError) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);
  fixture.dispatcher.SetDiagnosticsProvider(DiagnosticsProvider{
      nullptr,
      []() -> std::string {
        throw std::runtime_error("boom\r\nline");
      }});

  std::vector<RespValue> commands;
  commands.push_back(Command({"CLIENT", "LIST"}));

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), 1U);
  EXPECT_EQ(summary.responses[0],
            "-ERR command execution failed: boom  line\r\n");
}

TEST(CommandDispatcherTest, RScanTraversesAllPagesAcrossRegionsBinarySafe) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  const std::string binary_key("a\0b", 3);
  cluster.shard0()->values["0"] = "zero";
  cluster.shard0()->values[binary_key] = "bin";
  cluster.shard0()->values["alpha"] = "a";
  cluster.shard1()->values["m"] = "m";
  cluster.shard1()->values["middle"] = "mid";
  cluster.shard2()->values["t"] = "t";
  cluster.shard2()->values["zulu"] = "z";

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  RScanTraversalResult result;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunRScanTraversal(&loop, &dispatcher, "0", {"COUNT", "2"}, 20,
                        &result),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(result.exception);
  ASSERT_FALSE(result.bad_response);
  const std::vector<std::string> expected = {
      "0", binary_key, "alpha", "m", "middle", "t", "zulu"};
  EXPECT_EQ(result.keys, expected);
  EXPECT_EQ(result.page_sizes,
            (std::vector<std::size_t>{2, 2, 2, 1}));
  EXPECT_EQ(result.cursors,
            (std::vector<std::string>{
                "1:" + HexOf("alpha"), "1:" + HexOf("middle"),
                "1:" + HexOf("zulu"), "0"}));
}

TEST(CommandDispatcherTest, RScanMatchesPrefixesAndAdvancesCursor) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  const std::string ff_prefix("b\xFF", 2);
  cluster.shard0()->values["a1"] = "1";
  cluster.shard0()->values["a2"] = "2";
  cluster.shard0()->values["bd"] = "d";
  cluster.shard0()->values["be1"] = "1";
  cluster.shard0()->values["be2"] = "2";
  cluster.shard0()->values["bq"] = "q";
  cluster.shard0()->values[std::string("b\xFE", 2)] = "fe";
  cluster.shard0()->values[ff_prefix] = "ff";
  cluster.shard0()->values[std::string("b\xFF\x01", 3)] = "ff01";
  cluster.shard0()->values[std::string("b\xFF\xFF", 3)] = "ffff";
  cluster.shard0()->values["c"] = "c";

  const std::string all_ff_prefix("\xFF\xFF", 2);
  cluster.shard2()->values["z"] = "z";
  cluster.shard2()->values[all_ff_prefix] = "ff";
  cluster.shard2()->values[std::string("\xFF\xFF\x01", 3)] = "ff01";
  cluster.shard2()->values[std::string("\xFF\xFF\xFF", 3)] = "ffff";

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  RScanTraversalResult normal;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunRScanTraversal(&loop, &dispatcher, "0",
                        {"count", "1", "match", "be"}, 10, &normal),
      &timed_out);
  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(normal.exception);
  ASSERT_FALSE(normal.bad_response);
  EXPECT_EQ(normal.keys, (std::vector<std::string>{"be1", "be2"}));
  EXPECT_EQ(normal.cursors,
            (std::vector<std::string>{
                "1:" + HexOf("be2"), "0"}));

  // 前缀末尾含 0xFF 时，上界计算需从右向左跳过 0xFF 再进位。
  raftkv::EventLoop zero_ff_loop;
  ThreeShardCluster zero_ff_cluster(&zero_ff_loop);
  ASSERT_TRUE(zero_ff_cluster.Start());
  zero_ff_cluster.shard0()->values = cluster.shard0()->values;
  zero_ff_cluster.shard2()->values = cluster.shard2()->values;
  PdClient zero_ff_pd(
      &zero_ff_loop, MakePdOptions(Endpoint(zero_ff_cluster.pd_port())));
  RegionCache zero_ff_cache(&zero_ff_loop, &zero_ff_pd);
  KvBackendClient zero_ff_backend(
      &zero_ff_loop, &zero_ff_cache, MakeBackendOptions());
  CommandDispatcher zero_ff_dispatcher(&zero_ff_backend);

  RScanTraversalResult trailing_ff;
  StartDriver(
      &zero_ff_loop,
      RunRScanTraversal(&zero_ff_loop, &zero_ff_dispatcher, "0",
                        {"MATCH", ff_prefix, "COUNT", "1"}, 10,
                        &trailing_ff),
      &timed_out);
  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(trailing_ff.exception);
  ASSERT_FALSE(trailing_ff.bad_response);
  EXPECT_EQ(trailing_ff.keys,
            (std::vector<std::string>{
                ff_prefix, std::string("b\xFF\x01", 3),
                std::string("b\xFF\xFF", 3)}));
  EXPECT_EQ(trailing_ff.page_sizes,
            (std::vector<std::size_t>{1, 1, 1}));
  EXPECT_EQ(trailing_ff.cursors.back(), "0");
}

TEST(CommandDispatcherTest, RScanHandlesAllFfPrefixEmptyAndCursorBounds) {
  const std::string all_ff_prefix("\xFF\xFF", 2);

  // 全 0xFF 前缀无上界，仍应严格只返回匹配前缀的 Key。
  raftkv::EventLoop all_ff_loop;
  ThreeShardCluster all_ff_cluster(&all_ff_loop);
  ASSERT_TRUE(all_ff_cluster.Start());
  all_ff_cluster.shard2()->values["z"] = "z";
  all_ff_cluster.shard2()->values[all_ff_prefix] = "ff";
  all_ff_cluster.shard2()->values[std::string("\xFF\xFF\x01", 3)] = "ff01";
  all_ff_cluster.shard2()->values[std::string("\xFF\xFF\xFF", 3)] = "ffff";
  PdClient all_ff_pd(
      &all_ff_loop, MakePdOptions(Endpoint(all_ff_cluster.pd_port())));
  RegionCache all_ff_cache(&all_ff_loop, &all_ff_pd);
  KvBackendClient all_ff_backend(
      &all_ff_loop, &all_ff_cache, MakeBackendOptions());
  CommandDispatcher all_ff_dispatcher(&all_ff_backend);

  RScanTraversalResult all_ff;
  bool timed_out = false;
  StartDriver(
      &all_ff_loop,
      RunRScanTraversal(&all_ff_loop, &all_ff_dispatcher, "0",
                        {"MATCH", all_ff_prefix, "COUNT", "2"}, 10,
                        &all_ff),
      &timed_out);
  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(all_ff.exception);
  ASSERT_FALSE(all_ff.bad_response);
  EXPECT_EQ(all_ff.keys,
            (std::vector<std::string>{
                all_ff_prefix, std::string("\xFF\xFF\x01", 3),
                std::string("\xFF\xFF\xFF", 3)}));
  EXPECT_EQ(all_ff.cursors.back(), "0");

  // 续扫游标小于前缀时自动推进到前缀起点。
  raftkv::EventLoop advanced_loop;
  ThreeShardCluster advanced_cluster(&advanced_loop);
  ASSERT_TRUE(advanced_cluster.Start());
  advanced_cluster.shard0()->values["a1"] = "1";
  advanced_cluster.shard0()->values["a2"] = "2";
  advanced_cluster.shard0()->values["be1"] = "1";
  advanced_cluster.shard0()->values["be2"] = "2";
  PdClient advanced_pd(
      &advanced_loop,
      MakePdOptions(Endpoint(advanced_cluster.pd_port())));
  RegionCache advanced_cache(&advanced_loop, &advanced_pd);
  KvBackendClient advanced_backend(
      &advanced_loop, &advanced_cache, MakeBackendOptions());
  CommandDispatcher advanced_dispatcher(&advanced_backend);

  RScanTraversalResult advanced;
  StartDriver(
      &advanced_loop,
      RunRScanTraversal(&advanced_loop, &advanced_dispatcher,
                        "1:" + HexOf("a1"),
                        {"MATCH", "be", "COUNT", "1"}, 1, &advanced),
      &timed_out);
  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(advanced.exception);
  ASSERT_FALSE(advanced.bad_response);
  EXPECT_EQ(advanced.keys, (std::vector<std::string>{"be1"}));
  EXPECT_EQ(advanced.cursors,
            (std::vector<std::string>{"1:" + HexOf("be2")}));

  // 续扫游标已越过后缀区间上界时返回标准空页。
  raftkv::EventLoop beyond_loop;
  ThreeShardCluster beyond_cluster(&beyond_loop);
  ASSERT_TRUE(beyond_cluster.Start());
  beyond_cluster.shard0()->values["a1"] = "1";
  beyond_cluster.shard0()->values["be1"] = "1";
  beyond_cluster.shard0()->values["be2"] = "2";
  PdClient beyond_pd(
      &beyond_loop, MakePdOptions(Endpoint(beyond_cluster.pd_port())));
  RegionCache beyond_cache(&beyond_loop, &beyond_pd);
  KvBackendClient beyond_backend(
      &beyond_loop, &beyond_cache, MakeBackendOptions());
  CommandDispatcher beyond_dispatcher(&beyond_backend);

  RScanTraversalResult beyond;
  bool beyond_timed_out = false;
  StartDriver(
      &beyond_loop,
      RunRScanTraversal(&beyond_loop, &beyond_dispatcher,
                        "1:" + HexOf("zz"),
                        {"MATCH", "be", "COUNT", "1"}, 1, &beyond),
      &beyond_timed_out);
  ASSERT_FALSE(beyond_timed_out);
  ASSERT_FALSE(beyond.exception);
  ASSERT_FALSE(beyond.bad_response);
  EXPECT_TRUE(beyond.keys.empty());
  EXPECT_EQ(beyond.cursors, (std::vector<std::string>{"0"}));
  EXPECT_EQ(beyond.encoded_pages,
            (std::vector<std::string>{"*2\r\n$1\r\n0\r\n*0\r\n"}));
}

TEST(CommandDispatcherTest, RScanUsesDefaultCountAndLargeCountClamp) {
  raftkv::EventLoop loop;
  ThreeShardCluster cluster(&loop);
  ASSERT_TRUE(cluster.Start());

  std::vector<std::string> expected_small;
  for (int index = 0; index < 15; ++index) {
    std::string key = "k0";
    key.push_back(static_cast<char>('0' + (index / 10)));
    key.push_back(static_cast<char>('0' + (index % 10)));
    expected_small.push_back(key);
    cluster.shard0()->values[key] = "v";
  }

  PdClient pd_client(
      &loop, MakePdOptions(Endpoint(cluster.pd_port())));
  RegionCache cache(&loop, &pd_client);
  KvBackendClient backend(&loop, &cache, MakeBackendOptions());
  CommandDispatcher dispatcher(&backend);

  RScanTraversalResult default_count;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunRScanTraversal(&loop, &dispatcher, "0", {}, 10,
                        &default_count),
      &timed_out);
  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(default_count.exception);
  ASSERT_FALSE(default_count.bad_response);
  EXPECT_EQ(default_count.keys, expected_small);
  EXPECT_EQ(default_count.page_sizes,
            (std::vector<std::size_t>{10, 5}));
  EXPECT_EQ(default_count.cursors,
            (std::vector<std::string>{"1:" + HexOf("k010"), "0"}));

  raftkv::EventLoop big_loop;
  ThreeShardCluster big_cluster(&big_loop);
  ASSERT_TRUE(big_cluster.Start());
  std::vector<std::string> expected_big;
  for (int index = 0; index < 1002; ++index) {
    std::string key = "key";
    key.push_back(static_cast<char>('0' + (index / 1000) % 10));
    key.push_back(static_cast<char>('0' + (index / 100) % 10));
    key.push_back(static_cast<char>('0' + (index / 10) % 10));
    key.push_back(static_cast<char>('0' + index % 10));
    expected_big.push_back(key);
    big_cluster.shard0()->values[key] = "v";
  }

  PdClient big_pd(
      &big_loop, MakePdOptions(Endpoint(big_cluster.pd_port())));
  RegionCache big_cache(&big_loop, &big_pd);
  KvBackendClient big_backend(
      &big_loop, &big_cache, MakeBackendOptions());
  CommandDispatcher big_dispatcher(&big_backend);

  RScanTraversalResult clamped;
  bool big_timed_out = false;
  StartDriver(
      &big_loop,
      RunRScanTraversal(&big_loop, &big_dispatcher, "0",
                        {"COUNT", "5000"}, 5, &clamped),
      &big_timed_out);
  ASSERT_FALSE(big_timed_out);
  ASSERT_FALSE(clamped.exception);
  ASSERT_FALSE(clamped.bad_response);
  EXPECT_EQ(clamped.keys, expected_big);
  EXPECT_EQ(clamped.page_sizes,
            (std::vector<std::size_t>{1000, 2}));
  EXPECT_EQ(clamped.cursors,
            (std::vector<std::string>{"1:" + HexOf("key1000"), "0"}));
  EXPECT_LE(big_cluster.shard0()->max_scan_limit, 1001U);
  EXPECT_GE(big_cluster.shard0()->max_scan_limit, 1000U);
}

TEST(CommandDispatcherTest, RScanValidatesArgumentsAndPassesThroughErrors) {
  raftkv::EventLoop loop;
  DiagnosticFixture fixture(&loop);

  std::vector<RespValue> commands;
  std::vector<std::string> expected;

  commands.push_back(Command({"RSCAN"}));
  expected.push_back(
      "-ERR wrong number of arguments for 'RSCAN' command\r\n");
  for (const char* cursor : {"abc", "2:00", "1:abc", "1:gg", "1:",
                             "01"}) {
    commands.push_back(Command({"RSCAN", cursor}));
    expected.push_back("-ERR invalid cursor\r\n");
  }

  const std::vector<std::vector<std::string>> syntax_commands = {
      {"RSCAN", "0", "MATCH"},
      {"RSCAN", "0", "COUNT"},
      {"RSCAN", "0", "MATCH", "a", "MATCH", "b"},
      {"RSCAN", "0", "COUNT", "1", "COUNT", "2"},
      {"RSCAN", "0", "FOO", "bar"},
      {"RSCAN", "0", "MATCH", "a", "EXTRA"},
  };
  for (const std::vector<std::string>& arguments : syntax_commands) {
    commands.push_back(Command(arguments));
    expected.push_back("-ERR syntax error\r\n");
  }

  for (const char* count_text :
       {"0", "-1", "abc", "1.5", "999999999999999999999999999",
        "+1", ""}) {
    commands.push_back(Command({"RSCAN", "0", "COUNT", count_text}));
    expected.push_back(
        "-ERR value is not an integer or out of range\r\n");
  }

  CommandBatchSummary summary;
  bool timed_out = false;
  StartDriver(
      &loop,
      RunCommands(&loop, &fixture.dispatcher, std::move(commands),
                  &summary),
      &timed_out);

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(summary.exception);
  ASSERT_EQ(summary.responses.size(), expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(summary.responses[index], expected[index]);
  }

  raftkv::EventLoop error_loop;
  ThreeShardCluster error_cluster(&error_loop);
  ASSERT_TRUE(error_cluster.Start());
  error_cluster.shard0()->forced_scan_status =
      raftkv::proto::STATUS_CODE_INTERNAL;
  error_cluster.shard0()->forced_scan_message = "scan unavailable";

  PdClient error_pd(
      &error_loop, MakePdOptions(Endpoint(error_cluster.pd_port())));
  RegionCache error_cache(&error_loop, &error_pd);
  KvBackendClient error_backend(
      &error_loop, &error_cache, MakeBackendOptions());
  CommandDispatcher error_dispatcher(&error_backend);

  std::vector<RespValue> error_commands;
  error_commands.push_back(Command({"RSCAN", "0", "COUNT", "1"}));
  CommandBatchSummary error_summary;
  bool error_timed_out = false;
  StartDriver(
      &error_loop,
      RunCommands(&error_loop, &error_dispatcher,
                  std::move(error_commands), &error_summary),
      &error_timed_out);

  ASSERT_FALSE(error_timed_out);
  ASSERT_FALSE(error_summary.exception);
  ASSERT_EQ(error_summary.responses.size(), 1U);
  EXPECT_EQ(error_summary.responses[0],
            "-ERR scan unavailable\r\n");
}

TEST(CommandDispatcherTest, RejectsNullBackend) {
  EXPECT_THROW(CommandDispatcher(nullptr), std::invalid_argument);
}

}  // namespace
}  // namespace raftproxy
