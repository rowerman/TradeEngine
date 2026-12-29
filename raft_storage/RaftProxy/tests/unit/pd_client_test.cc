#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "pd.pb.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/rpc_server.h"
#include "raftpd/common/pd_methods.h"
#include "raftproxy/route/pd_client.h"

namespace raftproxy {
namespace {

std::string Endpoint(uint16_t port) {
  return "127.0.0.1:" + std::to_string(port);
}

PdClientOptions MakeOptions(std::string endpoint) {
  PdClientOptions options;
  options.endpoint = std::move(endpoint);
  options.rpc_timeout_ms = 2000;
  options.retry_interval_ms = 5;
  options.max_attempts = 400;
  options.max_redirects = 2;
  return options;
}

struct SwitchOutcome {
  std::optional<StatusOr<RegionRoute>> region;
  std::optional<StatusOr<uint64_t>> timestamp;
  bool exception = false;
};

struct SequentialRegionOutcome {
  std::optional<StatusOr<RegionRoute>> first;
  std::optional<StatusOr<RegionRoute>> second;
  bool exception = false;
};

struct RepeatedRegionOutcome {
  std::size_t completed = 0;
  bool correct = true;
  bool exception = false;
};

Task<void> RunRegionCall(
    raftkv::EventLoop* loop,
    PdClient* client,
    std::optional<StatusOr<RegionRoute>>* result,
    bool* completed) {
  result->emplace(co_await client->GetRegionByKey("key"));
  *completed = true;
  loop->Quit();
}

Task<void> RunSequentialRegionCalls(
    raftkv::EventLoop* loop,
    PdClient* client,
    SequentialRegionOutcome* outcome) {
  try {
    outcome->first.emplace(
        co_await client->GetRegionByKey("key-a"));
    outcome->second.emplace(
        co_await client->GetRegionByKey("key-b"));
  } catch (...) {
    outcome->exception = true;
  }
  loop->Quit();
}

Task<void> RunRepeatedRegionCalls(
    raftkv::EventLoop* loop,
    PdClient* client,
    std::size_t count,
    RepeatedRegionOutcome* outcome) {
  try {
    for (std::size_t index = 0; index < count; ++index) {
      StatusOr<RegionRoute> result = co_await client->GetRegionByKey(
          "key-" + std::to_string(index));
      if (!result.ok() || result.value().region_id != 61 ||
          result.value().leader_store_id != 11 ||
          result.value().leader_address != "127.0.0.1:9003") {
        outcome->correct = false;
        break;
      }
      ++outcome->completed;
    }
  } catch (...) {
    outcome->exception = true;
  }
  loop->Quit();
}

Task<void> RunSwitchCalls(
    raftkv::EventLoop* loop,
    PdClient* pd_client,
    TsoClient* tso_client,
    SwitchOutcome* outcome) {
  try {
    outcome->region.emplace(
        co_await pd_client->GetRegionByKey("user:42"));
    outcome->timestamp.emplace(
        co_await tso_client->GetTimestamp());
  } catch (...) {
    outcome->exception = true;
  }
  loop->Quit();
}

TEST(PdClientTest, FollowsLeaderHintForRegionAndTso) {
  raftkv::EventLoop loop;
  raftkv::RpcServer follower(
      &loop, "pd-follower", 0);
  raftkv::RpcServer leader(
      &loop, "pd-leader", 0);

  auto leader_region_response =
      std::make_shared<raftpd::proto::GetRegionResponse>();
  raftpd::proto::Region* region =
      leader_region_response->mutable_region();
  region->set_id(41);
  region->set_start_key("a");
  region->set_end_key("z");
  region->mutable_epoch()->set_conf_ver(3);
  region->mutable_epoch()->set_version(4);
  raftpd::proto::Peer* peer = region->add_peers();
  peer->set_id(7);
  peer->set_store_id(9);
  peer->set_role(raftpd::proto::PEER_ROLE_VOTER);
  *leader_region_response->mutable_leader() = *peer;
  leader_region_response->mutable_leader_store()->set_id(9);
  leader_region_response->mutable_leader_store()->set_address(
      "127.0.0.1:9001");

  auto leader_tso_response =
      std::make_shared<raftpd::proto::TsoResponse>();
  leader_tso_response->set_physical_ms(123);
  leader_tso_response->set_logical(7);
  leader_tso_response->set_count(1);

  ASSERT_TRUE(leader.RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [leader_region_response](const raftkv::RpcFrame&,
                               raftkv::RpcReplyCallback done) {
        done(raftkv::Status::OK(), leader_region_response.get());
      }).ok());
  ASSERT_TRUE(leader.RegisterMethod(
      raftpd::kPdGetTsoRpcMethod,
      [leader_tso_response](const raftkv::RpcFrame&,
                            raftkv::RpcReplyCallback done) {
        done(raftkv::Status::OK(), leader_tso_response.get());
      }).ok());
  ASSERT_TRUE(leader.Start().ok());
  const std::string leader_endpoint = Endpoint(leader.Port());

  ASSERT_TRUE(follower.RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [leader_endpoint](const raftkv::RpcFrame&,
                        raftkv::RpcReplyCallback done) {
        raftpd::proto::GetRegionResponse response;
        response.set_error("NotLeader: follower");
        response.set_leader_hint(leader_endpoint);
        done(raftkv::Status::OK(), &response);
      }).ok());
  ASSERT_TRUE(follower.RegisterMethod(
      raftpd::kPdGetTsoRpcMethod,
      [leader_endpoint](const raftkv::RpcFrame&,
                        raftkv::RpcReplyCallback done) {
        raftpd::proto::TsoResponse response;
        response.set_error("NotLeader: follower");
        response.set_leader_hint(leader_endpoint);
        done(raftkv::Status::OK(), &response);
      }).ok());
  ASSERT_TRUE(follower.Start().ok());

  PdClient pd_client(&loop, MakeOptions(Endpoint(follower.Port())));
  TsoClient tso_client(
      &loop, MakeOptions(Endpoint(follower.Port())));
  SwitchOutcome outcome;
  auto driver = DriveTask(RunSwitchCalls(
      &loop, &pd_client, &tso_client, &outcome));
  bool timed_out = false;
  loop.QueueInLoop([&] { driver.Resume(); });
  loop.RunAfter(5000, [&] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(outcome.exception);
  ASSERT_TRUE(outcome.region.has_value());
  ASSERT_TRUE(outcome.timestamp.has_value());
  ASSERT_TRUE(outcome.region->ok());
  ASSERT_TRUE(outcome.timestamp->ok());

  const RegionRoute& route = outcome.region->value();
  EXPECT_EQ(route.region_id, 41U);
  EXPECT_EQ(route.start_key, "a");
  EXPECT_EQ(route.end_key, "z");
  EXPECT_EQ(route.epoch_conf_ver, 3U);
  EXPECT_EQ(route.epoch_version, 4U);
  EXPECT_EQ(route.leader_peer_id, 7U);
  EXPECT_EQ(route.leader_store_id, 9U);
  EXPECT_EQ(route.leader_address, "127.0.0.1:9001");
  EXPECT_EQ(outcome.timestamp->value(), (123U << 18U) | 7U);

  follower.Stop();
  leader.Stop();
}

TEST(PdClientTest, ReturnsNotLeaderWithoutHint) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-no-hint", 0);
  ASSERT_TRUE(server.RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
        raftpd::proto::GetRegionResponse response;
        response.set_error("NotLeader: no leader hint");
        done(raftkv::Status::OK(), &response);
      }).ok());
  ASSERT_TRUE(server.Start().ok());

  PdClient client(&loop, MakeOptions(Endpoint(server.Port())));
  std::optional<StatusOr<RegionRoute>> result;
  bool completed = false;
  auto driver =
      DriveTask(RunRegionCall(&loop, &client, &result, &completed));
  bool timed_out = false;

  loop.QueueInLoop([&] { driver.Resume(); });
  loop.RunAfter(3000, [&] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();

  EXPECT_FALSE(timed_out);
  EXPECT_TRUE(completed);
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(result->ok());
  EXPECT_EQ(result->status().code(), raftkv::Code::kNotLeader);

  server.Stop();
}

TEST(PdClientTest, HandlesConsecutiveSuccessfulRegionCalls) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-sequential", 0);
  auto response =
      std::make_shared<raftpd::proto::GetRegionResponse>();
  raftpd::proto::Region* region = response->mutable_region();
  region->set_id(51);
  region->set_start_key("");
  region->set_end_key("z");
  region->mutable_epoch()->set_conf_ver(1);
  region->mutable_epoch()->set_version(2);
  response->mutable_leader()->set_id(8);
  response->mutable_leader()->set_store_id(10);
  response->mutable_leader_store()->set_id(10);
  response->mutable_leader_store()->set_address("127.0.0.1:9002");
  ASSERT_TRUE(server.RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [response](const raftkv::RpcFrame&,
                 raftkv::RpcReplyCallback done) {
        done(raftkv::Status::OK(), response.get());
      }).ok());
  ASSERT_TRUE(server.Start().ok());

  PdClient client(&loop, MakeOptions(Endpoint(server.Port())));
  SequentialRegionOutcome outcome;
  bool timed_out = false;
  auto driver =
      DriveTask(RunSequentialRegionCalls(&loop, &client, &outcome));
  loop.QueueInLoop([&] { driver.Resume(); });
  loop.RunAfter(3000, [&] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(outcome.exception);
  ASSERT_TRUE(outcome.first.has_value());
  ASSERT_TRUE(outcome.second.has_value());
  ASSERT_TRUE(outcome.first->ok());
  ASSERT_TRUE(outcome.second->ok());
  EXPECT_EQ(outcome.first->value().region_id, 51U);
  EXPECT_EQ(outcome.second->value().region_id, 51U);

  server.Stop();
}

TEST(PdClientTest, HandlesRepeatedSuccessfulRegionCalls) {
  constexpr std::size_t kCallCount = 1000;
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-repeated", 0);
  auto response =
      std::make_shared<raftpd::proto::GetRegionResponse>();
  raftpd::proto::Region* region = response->mutable_region();
  region->set_id(61);
  region->set_start_key("");
  region->set_end_key("z");
  region->mutable_epoch()->set_conf_ver(1);
  region->mutable_epoch()->set_version(2);
  response->mutable_leader()->set_id(9);
  response->mutable_leader()->set_store_id(11);
  response->mutable_leader_store()->set_id(11);
  response->mutable_leader_store()->set_address("127.0.0.1:9003");
  std::size_t request_count = 0;
  ASSERT_TRUE(server.RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [response, &request_count](const raftkv::RpcFrame&,
                                 raftkv::RpcReplyCallback done) {
        ++request_count;
        done(raftkv::Status::OK(), response.get());
      }).ok());
  ASSERT_TRUE(server.Start().ok());

  PdClient client(&loop, MakeOptions(Endpoint(server.Port())));
  RepeatedRegionOutcome outcome;
  bool timed_out = false;
  auto driver =
      DriveTask(RunRepeatedRegionCalls(&loop, &client, kCallCount, &outcome));
  loop.QueueInLoop([&] { driver.Resume(); });
  loop.RunAfter(10000, [&] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(outcome.exception);
  EXPECT_TRUE(outcome.correct);
  EXPECT_EQ(outcome.completed, kCallCount);
  EXPECT_EQ(request_count, kCallCount);

  server.Stop();
}

TEST(PdClientTest, RejectsIncompleteRegionAndTsoResponses) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-invalid-response", 0);
  ASSERT_TRUE(server.RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
        raftpd::proto::GetRegionResponse response;
        done(raftkv::Status::OK(), &response);
      }).ok());
  ASSERT_TRUE(server.RegisterMethod(
      raftpd::kPdGetTsoRpcMethod,
      [](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
        raftpd::proto::TsoResponse response;
        response.set_count(2);
        response.set_physical_ms(1);
        done(raftkv::Status::OK(), &response);
      }).ok());
  ASSERT_TRUE(server.Start().ok());

  PdClient pd_client(&loop, MakeOptions(Endpoint(server.Port())));
  TsoClient tso_client(
      &loop, MakeOptions(Endpoint(server.Port())));
  SwitchOutcome outcome;
  auto driver = DriveTask(RunSwitchCalls(
      &loop, &pd_client, &tso_client, &outcome));
  bool timed_out = false;
  loop.QueueInLoop([&] { driver.Resume(); });
  loop.RunAfter(3000, [&] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(outcome.exception);
  ASSERT_TRUE(outcome.region.has_value());
  ASSERT_TRUE(outcome.timestamp.has_value());
  EXPECT_FALSE(outcome.region->ok());
  EXPECT_EQ(outcome.region->status().code(),
            raftkv::Code::kCorruption);
  EXPECT_FALSE(outcome.timestamp->ok());
  EXPECT_EQ(outcome.timestamp->status().code(),
            raftkv::Code::kCorruption);

  server.Stop();
}

TEST(PdClientTest, RejectsInvalidOptions) {
  raftkv::EventLoop loop;
  PdClientOptions options;
  options.endpoint = "missing-port-separator";
  EXPECT_THROW(PdClient(&loop, options), std::invalid_argument);

  options.endpoint = "127.0.0.1:1";
  options.rpc_timeout_ms = 0;
  EXPECT_THROW(PdClient(&loop, options), std::invalid_argument);
  EXPECT_THROW(TsoClient(&loop, options), std::invalid_argument);
}

TEST(PdClientTest, RotatesAcrossConfiguredPdEndpoints) {
  raftkv::EventLoop loop;
  raftkv::RpcServer follower(&loop, "pd-list-follower", 0);
  raftkv::RpcServer leader(&loop, "pd-list-leader", 0);
  ASSERT_TRUE(follower.RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
        raftpd::proto::GetRegionResponse response;
        response.set_error("NotLeader: no hint");
        done(raftkv::Status::OK(), &response);
      }).ok());
  auto response =
      std::make_shared<raftpd::proto::GetRegionResponse>();
  response->mutable_region()->set_id(71);
  response->mutable_leader()->set_id(1);
  response->mutable_leader()->set_store_id(1);
  response->mutable_leader_store()->set_id(1);
  response->mutable_leader_store()->set_address("127.0.0.1:9001");
  ASSERT_TRUE(leader.RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [response](const raftkv::RpcFrame&,
                 raftkv::RpcReplyCallback done) {
        done(raftkv::Status::OK(), response.get());
      }).ok());
  ASSERT_TRUE(follower.Start().ok());
  ASSERT_TRUE(leader.Start().ok());

  PdClientOptions options = MakeOptions({});
  options.endpoint.clear();
  options.endpoints = {
      Endpoint(follower.Port()), Endpoint(leader.Port())};
  PdClient client(&loop, std::move(options));
  std::optional<StatusOr<RegionRoute>> result;
  bool completed = false;
  auto driver =
      DriveTask(RunRegionCall(&loop, &client, &result, &completed));
  bool timed_out = false;
  loop.QueueInLoop([&] { driver.Resume(); });
  loop.RunAfter(3000, [&] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();

  ASSERT_FALSE(timed_out);
  ASSERT_TRUE(completed);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->ok());
  EXPECT_EQ(result->value().region_id, 71U);
  follower.Stop();
  leader.Stop();
}

struct MockTsoState {
  bool ok = true;
  uint64_t physical_ms = 123;
  uint64_t logical = 7;
};

struct PollTask {
  raftkv::EventLoop* loop = nullptr;
  std::function<bool()> predicate;
  std::function<void()> on_ready;
  std::chrono::steady_clock::time_point deadline;
  bool* timed_out = nullptr;
};

void PollTaskStep(std::shared_ptr<PollTask> task) {
  if (task->predicate()) {
    std::move(task->on_ready)();
    return;
  }
  if (std::chrono::steady_clock::now() >= task->deadline) {
    if (task->timed_out != nullptr) {
      *task->timed_out = true;
    }
    task->loop->Quit();
    return;
  }
  task->loop->RunAfter(1, [task = std::move(task)]() mutable {
    PollTaskStep(std::move(task));
  });
}

// 在 EventLoop 上小周期轮询 predicate；满足后执行 on_ready，超时退出循环。
void WaitFor(raftkv::EventLoop* loop,
             std::function<bool()> predicate,
             std::function<void()> on_ready,
             bool* timed_out,
             uint64_t timeout_ms = 3000) {
  auto task = std::make_shared<PollTask>();
  task->loop = loop;
  task->predicate = std::move(predicate);
  task->on_ready = std::move(on_ready);
  task->deadline = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(timeout_ms);
  task->timed_out = timed_out;
  loop->RunAfter(0, [task = std::move(task)]() mutable {
    PollTaskStep(std::move(task));
  });
}

struct TsoSequenceOutcome {
  std::vector<StatusOr<uint64_t>> results;
  bool exception = false;
};

raftkv::Status RegisterTsoHandler(
    raftkv::RpcServer* server,
    const std::shared_ptr<MockTsoState>& state) {
  return server->RegisterMethod(
      raftpd::kPdGetTsoRpcMethod,
      [state](const raftkv::RpcFrame&,
              raftkv::RpcReplyCallback done) {
        auto response =
            std::make_shared<raftpd::proto::TsoResponse>();
        if (!state->ok) {
          response->set_error("InvalidArgument: injected failure");
        } else {
          response->set_physical_ms(state->physical_ms);
          response->set_logical(state->logical);
          response->set_count(1);
        }
        done(raftkv::Status::OK(), response.get());
      });
}

Task<void> RunTsoSequence(
    raftkv::EventLoop* loop,
    TsoClient* client,
    const std::shared_ptr<MockTsoState>& state,
    std::size_t successes,
    std::size_t failures,
    TsoSequenceOutcome* outcome) {
  try {
    for (std::size_t index = 0; index < successes; ++index) {
      state->ok = true;
      outcome->results.emplace_back(
          co_await client->GetTimestamp());
    }
    for (std::size_t index = 0; index < failures; ++index) {
      state->ok = false;
      outcome->results.emplace_back(
          co_await client->GetTimestamp());
    }
  } catch (...) {
    outcome->exception = true;
  }
  loop->Quit();
}

TEST(PdClientTest, CachedTsoSnapshotTracksFetches) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-tso-snapshot", 0);
  auto state = std::make_shared<MockTsoState>();
  ASSERT_TRUE(RegisterTsoHandler(&server, state).ok());
  ASSERT_TRUE(server.Start().ok());

  TsoClient client(&loop, MakeOptions(Endpoint(server.Port())));
  TsoSnapshot snapshot = client.GetCachedTsoSnapshot();
  EXPECT_FALSE(snapshot.valid);
  EXPECT_EQ(snapshot.last_tso, 0U);
  EXPECT_EQ(snapshot.last_latency_us, 0U);
  EXPECT_EQ(snapshot.updated_at_unix_ms, 0U);
  EXPECT_EQ(snapshot.fetch_successes, 0U);
  EXPECT_EQ(snapshot.fetch_failures, 0U);

  TsoSequenceOutcome outcome;
  auto driver =
      DriveTask(RunTsoSequence(&loop, &client, state, 1, 1, &outcome));
  bool timed_out = false;
  loop.QueueInLoop([&] { driver.Resume(); });
  loop.RunAfter(3000, [&] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(outcome.exception);
  ASSERT_EQ(outcome.results.size(), 2U);
  ASSERT_TRUE(outcome.results[0].ok());
  EXPECT_EQ(outcome.results[0].value(), (123U << 18U) | 7U);
  EXPECT_FALSE(outcome.results[1].ok());

  snapshot = client.GetCachedTsoSnapshot();
  EXPECT_TRUE(snapshot.valid);
  EXPECT_EQ(snapshot.last_tso, (123U << 18U) | 7U);
  EXPECT_GT(snapshot.updated_at_unix_ms, 0U);
  EXPECT_EQ(snapshot.fetch_successes, 1U);
  EXPECT_EQ(snapshot.fetch_failures, 1U);

  server.Stop();
}

TEST(PdClientTest, ConcurrentCachedTsoSnapshotReads) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-tso-concurrent", 0);
  auto state = std::make_shared<MockTsoState>();
  ASSERT_TRUE(RegisterTsoHandler(&server, state).ok());
  ASSERT_TRUE(server.Start().ok());

  TsoClient client(&loop, MakeOptions(Endpoint(server.Port())));
  constexpr std::size_t kFetches = 50;
  std::atomic<bool> finished{false};
  std::atomic<bool> consistent{true};
  std::thread reader([&] {
    while (!finished.load(std::memory_order_acquire)) {
      TsoSnapshot snapshot = client.GetCachedTsoSnapshot();
      if (snapshot.valid != (snapshot.fetch_successes > 0)) {
        consistent.store(false, std::memory_order_relaxed);
      }
      if (snapshot.valid && snapshot.last_tso == 0) {
        consistent.store(false, std::memory_order_relaxed);
      }
      if (snapshot.fetch_failures != 0) {
        consistent.store(false, std::memory_order_relaxed);
      }
    }
  });

  TsoSequenceOutcome outcome;
  auto driver = DriveTask(
      RunTsoSequence(&loop, &client, state, kFetches, 0, &outcome));
  bool timed_out = false;
  loop.QueueInLoop([&] { driver.Resume(); });
  loop.RunAfter(5000, [&] {
    timed_out = true;
    loop.Quit();
  });
  loop.Loop();
  finished.store(true, std::memory_order_release);
  reader.join();

  ASSERT_FALSE(timed_out);
  ASSERT_FALSE(outcome.exception);
  EXPECT_TRUE(consistent.load());
  EXPECT_EQ(outcome.results.size(), kFetches);
  for (const StatusOr<uint64_t>& result : outcome.results) {
    EXPECT_TRUE(result.ok());
  }
  TsoSnapshot snapshot = client.GetCachedTsoSnapshot();
  EXPECT_TRUE(snapshot.valid);
  EXPECT_EQ(snapshot.fetch_successes, kFetches);
  EXPECT_EQ(snapshot.fetch_failures, 0U);

  server.Stop();
}

TEST(PdClientTest, BackgroundRefreshUpdatesCachedSnapshot) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-tso-background", 0);
  auto state = std::make_shared<MockTsoState>();
  ASSERT_TRUE(RegisterTsoHandler(&server, state).ok());
  ASSERT_TRUE(server.Start().ok());

  TsoClient client(&loop, MakeOptions(Endpoint(server.Port())));
  EXPECT_THROW(client.StartBackgroundRefresh(0), std::invalid_argument);
  std::atomic<bool> finished{false};
  std::atomic<bool> consistent{true};
  std::thread reader([&] {
    while (!finished.load(std::memory_order_acquire)) {
      TsoSnapshot snapshot = client.GetCachedTsoSnapshot();
      if (snapshot.valid != (snapshot.fetch_successes > 0)) {
        consistent.store(false, std::memory_order_relaxed);
      }
      if (snapshot.fetch_failures != 0) {
        consistent.store(false, std::memory_order_relaxed);
      }
    }
  });
  client.StartBackgroundRefresh(5);
  client.StartBackgroundRefresh(5);
  bool timed_out = false;
  WaitFor(
      &loop,
      [&] {
        return client.GetCachedTsoSnapshot().fetch_successes >= 1U;
      },
      [&] {
        client.StopBackgroundRefresh();
        WaitFor(
            &loop,
            [&] { return !client.HasInFlightBackgroundRefresh(); },
            [&] { loop.Quit(); }, &timed_out);
      },
      &timed_out);
  loop.Loop();
  finished.store(true, std::memory_order_release);
  reader.join();

  EXPECT_FALSE(timed_out);
  EXPECT_TRUE(consistent.load());
  TsoSnapshot snapshot = client.GetCachedTsoSnapshot();
  EXPECT_TRUE(snapshot.valid);
  EXPECT_EQ(snapshot.valid, snapshot.fetch_successes > 0);
  EXPECT_GE(snapshot.fetch_successes, 1U);
  EXPECT_EQ(snapshot.fetch_failures, 0U);

  server.Stop();
}

TEST(PdClientTest, BackgroundRefreshLongIntervalStopNoLeak) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-tso-long-interval", 0);
  auto state = std::make_shared<MockTsoState>();
  ASSERT_TRUE(RegisterTsoHandler(&server, state).ok());
  ASSERT_TRUE(server.Start().ok());

  TsoClient client(&loop, MakeOptions(Endpoint(server.Port())));
  const auto start = std::chrono::steady_clock::now();
  client.StartBackgroundRefresh(5000);
  bool timed_out = false;
  WaitFor(
      &loop,
      [&] {
        return client.GetCachedTsoSnapshot().fetch_successes >= 1U;
      },
      [&] {
        client.StopBackgroundRefresh();
        WaitFor(
            &loop,
            [&] { return !client.HasInFlightBackgroundRefresh(); },
            [&] { loop.Quit(); }, &timed_out);
      },
      &timed_out);
  loop.Loop();
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start);

  EXPECT_FALSE(timed_out);
  EXPECT_LT(elapsed, std::chrono::milliseconds(1000));
  EXPECT_FALSE(client.HasInFlightBackgroundRefresh());
  TsoSnapshot snapshot = client.GetCachedTsoSnapshot();
  EXPECT_TRUE(snapshot.valid);
  EXPECT_EQ(snapshot.valid, snapshot.fetch_successes > 0);
  EXPECT_GE(snapshot.fetch_successes, 1U);

  server.Stop();
}

TEST(PdClientTest, BackgroundRefreshSupportsImmediateRestart) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "pd-tso-restart", 0);
  auto state = std::make_shared<MockTsoState>();
  ASSERT_TRUE(RegisterTsoHandler(&server, state).ok());
  ASSERT_TRUE(server.Start().ok());

  TsoClient client(&loop, MakeOptions(Endpoint(server.Port())));
  // 事件循环启动前停止并立即重启。
  client.StartBackgroundRefresh(5000);
  client.StopBackgroundRefresh();
  client.StartBackgroundRefresh(5);
  uint64_t baseline = 0;
  bool timed_out = false;
  WaitFor(
      &loop,
      [&] {
        return client.GetCachedTsoSnapshot().fetch_successes >= 1U;
      },
      [&] {
        client.StopBackgroundRefresh();
        WaitFor(
            &loop,
            [&] { return !client.HasInFlightBackgroundRefresh(); },
            [&] {
              baseline = client.GetCachedTsoSnapshot().fetch_successes;
              // 首轮刷新完成并 drain 后，再次启动 5000ms 刷新。
              client.StartBackgroundRefresh(5000);
              WaitFor(
                  &loop,
                  [&] {
                    return client.GetCachedTsoSnapshot().fetch_successes >
                           baseline;
                  },
                  [&] {
                    client.StopBackgroundRefresh();
                    // 停止后立即以 5ms 重启，不等待旧代际 drain。
                    client.StartBackgroundRefresh(5);
                    WaitFor(
                        &loop,
                        [&] {
                          return client.GetCachedTsoSnapshot().fetch_successes >=
                                 baseline + 2U;
                        },
                        [&] {
                          client.StopBackgroundRefresh();
                          WaitFor(
                              &loop,
                              [&] {
                                return !client.HasInFlightBackgroundRefresh();
                              },
                              [&] { loop.Quit(); }, &timed_out);
                        },
                        &timed_out);
                  },
                  &timed_out);
            },
            &timed_out);
      },
      &timed_out);
  loop.Loop();

  ASSERT_FALSE(timed_out);
  EXPECT_FALSE(client.HasInFlightBackgroundRefresh());
  TsoSnapshot snapshot = client.GetCachedTsoSnapshot();
  EXPECT_TRUE(snapshot.valid);
  EXPECT_EQ(snapshot.valid, snapshot.fetch_successes > 0);
  EXPECT_GE(snapshot.fetch_successes, baseline + 2U);
  EXPECT_EQ(snapshot.fetch_failures, 0U);

  server.Stop();
}

}  // namespace
}  // namespace raftproxy
