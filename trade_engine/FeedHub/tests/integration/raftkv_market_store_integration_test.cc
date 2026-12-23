#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/storage/kv_market_store.h"
#include "feedhub/storage/raftkv_market_kv_client.h"
#include "raftkv/client/kv_client.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/server/kv_server.h"

namespace {

constexpr trading::SymbolId kSymbolId = 77;
constexpr std::uint64_t kNanosecondsPerMillisecond = 1'000'000ULL;
constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000ULL;
constexpr std::uint64_t kMinute = 60 * kNanosecondsPerSecond;
constexpr std::uint64_t kBaseTimestamp =
    1'700'000'000'000'000'000ULL;

class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/feedhub-raftkv-test-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& path() const noexcept {
    return path_;
  }

 private:
  std::string path_;
};

class PhaseState {
 public:
  void Finish(std::string failure = {}) {
    std::lock_guard lock{mutex_};
    if (done_.load(std::memory_order_relaxed)) {
      return;
    }
    failure_ = std::move(failure);
    done_.store(true, std::memory_order_release);
  }

  [[nodiscard]] bool done() const noexcept {
    return done_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::string failure() const {
    std::lock_guard lock{mutex_};
    return failure_;
  }

 private:
  mutable std::mutex mutex_;
  std::string failure_;
  std::atomic<bool> done_{false};
};

void Check(bool condition, const char* message, std::string* failure) {
  if (!condition && failure->empty()) {
    *failure = message;
  }
}

bool WaitUntilKvReady(
    feedhub::RaftKvMarketKvClient& client,
    std::string* failure) {
  std::string value;
  for (int attempt = 0; attempt < 500; ++attempt) {
    const feedhub::MarketKvGetStatus status =
        client.Get("feedhub/integration/ready", &value);
    if (status == feedhub::MarketKvGetStatus::kNotFound ||
        status == feedhub::MarketKvGetStatus::kOk) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  *failure = "RaftKV 未在 10 秒内选出可读 Leader";
  return false;
}

feedhub::OhlcvBar MakeBar(std::size_t index) {
  const std::int64_t base = static_cast<std::int64_t>(index) + 100;
  return {
      .symbol_id = kSymbolId,
      .period = feedhub::BarPeriod::k1m,
      .start_time_ns = kBaseTimestamp + index * kMinute,
      .end_time_ns = kBaseTimestamp + (index + 1) * kMinute,
      .open = base,
      .high = base + 2,
      .low = base - 1,
      .close = base + 1,
      .volume = static_cast<trading::Qty>(index + 10),
      .turnover = static_cast<trading::Price>((index + 10) * (base + 1)),
      .is_incomplete = index == 4,
  };
}

feedhub::L2Snapshot MakeSnapshot(std::size_t index) {
  feedhub::L2Snapshot snapshot;
  snapshot.symbol_id = kSymbolId;
  snapshot.last_feed_seq_num = index + 1;
  snapshot.timestamp_ns =
      kBaseTimestamp + index * kNanosecondsPerMillisecond;
  snapshot.bid_count = 2;
  snapshot.ask_count = 2;
  snapshot.bids[0] = {
      .price = 100,
      .total_qty = static_cast<trading::Qty>(10 + index),
      .order_count = 2,
  };
  snapshot.bids[1] = {
      .price = 99,
      .total_qty = 20,
      .order_count = 3,
  };
  snapshot.asks[0] = {
      .price = 101,
      .total_qty = static_cast<trading::Qty>(11 + index),
      .order_count = 2,
  };
  snapshot.asks[1] = {
      .price = 102,
      .total_qty = 21,
      .order_count = 3,
  };
  return snapshot;
}

feedhub::MarketTickRecord MakeTick(
    trading::SeqNum sequence) {
  return {
      .symbol_id = kSymbolId,
      .timestamp_ns = kBaseTimestamp + 30 * kNanosecondsPerSecond,
      .feed_seq_num = sequence,
      .price = static_cast<trading::Price>(200 + sequence),
      .qty = static_cast<trading::Qty>(sequence),
      .aggressor_side =
          sequence % 2 == 0 ? trading::Side::kBuy : trading::Side::kSell,
  };
}

std::string RunRealRaftKvPhase(
    const std::string& data_directory,
    const std::function<
        void(feedhub::KvMarketStore&,
             feedhub::RaftKvMarketKvClient&,
             std::string*)>& operation) {
  raftkv::EventLoop loop;
  raftkv::KVServerOptions server_options;
  server_options.local_node = {1, "127.0.0.1", 0};
  server_options.listen_ip = "127.0.0.1";
  server_options.data_directory = data_directory;
  server_options.raft_options.election_timeout_min_ms = 100;
  server_options.raft_options.election_timeout_max_ms = 200;
  server_options.raft_options.heartbeat_interval_ms = 30;
  server_options.raft_options.read_index_timeout_ms = 1000;

  std::unique_ptr<raftkv::KVServer> server;
  if (!raftkv::KVServer::Create(
          &loop, std::move(server_options), &server)
           .ok() ||
      !server->Start().ok()) {
    return "真实 RaftKV 服务启动失败";
  }

  raftkv::KVClientOptions client_options;
  client_options.endpoints.push_back(
      {"127.0.0.1", server->Port()});
  client_options.request_timeout_ms = 1000;
  client_options.max_retries = 10;
  client_options.tcp_client_options.initial_retry_delay_ms = 5;
  client_options.tcp_client_options.max_retry_delay_ms = 50;
  std::unique_ptr<raftkv::KVClient> kv_client;
  if (!raftkv::KVClient::Create(
          &loop, std::move(client_options), &kv_client)
           .ok() ||
      !kv_client->Start().ok()) {
    server->Stop();
    return "真实 RaftKV 客户端启动失败";
  }

  PhaseState state;
  std::thread worker([&] {
    std::string failure;
    try {
      feedhub::RaftKvMarketKvClient raft_client{&*kv_client, 3};
      feedhub::KvMarketStore store{raft_client};
      if (WaitUntilKvReady(raft_client, &failure)) {
        operation(store, raft_client, &failure);
      }
    } catch (const std::exception& error) {
      failure = error.what();
    }
    state.Finish(std::move(failure));
  });

  loop.RunEvery(10, [&state, &loop] {
    if (state.done()) {
      loop.Quit();
    }
  });
  loop.RunAfter(30'000, [&state, &loop] {
    state.Finish("真实 RaftKV 集成测试超时");
    loop.Quit();
  });
  loop.Loop();

  kv_client->Stop();
  server->Stop();
  worker.join();
  return state.failure();
}

void WriteMarketData(
    feedhub::KvMarketStore& store,
    feedhub::RaftKvMarketKvClient& raft_client,
    std::string* failure) {
  Check(
      raft_client.Get(
          "feedhub/integration/invalid", nullptr) ==
          feedhub::MarketKvGetStatus::kError,
      "空 Get 输出未返回错误", failure);
  const std::array invalid_delete{
      feedhub::MarketKvMutation{
          .type = feedhub::MarketKvMutationType::kDelete,
          .key = "feedhub/integration/invalid-delete",
          .value = "must-be-empty",
      },
  };
  Check(
      !raft_client.Apply(invalid_delete),
      "非法 Delete 批次未被拒绝", failure);
  Check(
      !raft_client.Scan("", "", nullptr),
      "空 Scan 输出未返回错误", failure);

  std::vector<feedhub::OhlcvBar> bars;
  for (std::size_t index = 0; index < 11; ++index) {
    bars.push_back(MakeBar(index));
  }
  Check(store.WriteBarsBatch(bars), "K 线真实写入失败", failure);

  const std::array snapshots{
      MakeSnapshot(0),
      MakeSnapshot(1),
      MakeSnapshot(2),
  };
  Check(
      store.WriteL2SnapshotsBatch(snapshots),
      "L2 真实写入失败", failure);

  const std::array ticks{
      MakeTick(5),
      MakeTick(1),
      MakeTick(3),
      MakeTick(2),
      MakeTick(4),
  };
  Check(store.WriteTicksBatch(ticks), "Tick 真实写入失败", failure);
  Check(
      store.UpdateCheckpoint(
          "feed-real",
          {.last_feed_seq_num = 50, .timestamp_ns = kBaseTimestamp}),
      "断点真实写入失败", failure);

  std::vector<feedhub::OhlcvBar> loaded_bars;
  Check(
      store.QueryBars(
          kSymbolId, feedhub::BarPeriod::k1m, kBaseTimestamp,
          kBaseTimestamp + 11 * kMinute, 20, &loaded_bars),
      "K 线真实查询失败", failure);
  Check(loaded_bars.size() == bars.size(), "K 线数量不一致", failure);
  if (loaded_bars.size() == bars.size()) {
    for (std::size_t index = 0; index < bars.size(); ++index) {
      Check(
          loaded_bars[index].start_time_ns ==
                  bars[index].start_time_ns &&
              loaded_bars[index].close == bars[index].close &&
              loaded_bars[index].volume == bars[index].volume &&
              loaded_bars[index].is_incomplete ==
                  bars[index].is_incomplete,
          "K 线真实往返内容不一致", failure);
    }
  }

  std::array<feedhub::MarketKvMutation, 2> delete_fixture{{
      {
          .type = feedhub::MarketKvMutationType::kPut,
          .key = "feedhub/integration/delete",
          .value = "value",
      },
      {
          .type = feedhub::MarketKvMutationType::kDelete,
          .key = "feedhub/integration/delete",
          .value = {},
      },
  }};
  Check(
      raft_client.Apply(delete_fixture),
      "真实 Put/Delete 批次失败", failure);
  std::string deleted_value;
  Check(
      raft_client.Get(
          "feedhub/integration/delete", &deleted_value) ==
          feedhub::MarketKvGetStatus::kNotFound,
      "真实 Delete 后 Key 仍存在", failure);
}

void VerifyPersistedMarketData(
    feedhub::KvMarketStore& store,
    feedhub::RaftKvMarketKvClient&,
    std::string* failure) {
  std::vector<feedhub::OhlcvBar> bars;
  Check(
      store.QueryBars(
          kSymbolId, feedhub::BarPeriod::k1m, kBaseTimestamp,
          kBaseTimestamp + 11 * kMinute, 20, &bars),
      "重启后 K 线查询失败", failure);
  Check(bars.size() == 11, "重启后 K 线数量不一致", failure);
  if (bars.size() == 11) {
    Check(
        bars[4].is_incomplete && bars[10].close == 111,
        "重启后 K 线内容不一致", failure);
  }

  std::vector<feedhub::L2Snapshot> snapshots;
  Check(
      store.QueryL2Snapshots(
          kSymbolId, kBaseTimestamp,
          kBaseTimestamp + 3 * kNanosecondsPerMillisecond, 10,
          &snapshots),
      "重启后 L2 查询失败", failure);
  Check(
      snapshots.size() == 3 && snapshots[2].bids[0].total_qty == 12,
      "重启后 L2 内容不一致", failure);

  std::vector<feedhub::MarketTickRecord> ticks;
  Check(
      store.QueryTicks(
          kSymbolId,
          kBaseTimestamp + 30 * kNanosecondsPerSecond,
          kBaseTimestamp + 30 * kNanosecondsPerSecond + 1, 10,
          &ticks),
      "重启后 Tick 查询失败", failure);
  Check(ticks.size() == 5, "重启后 Tick 数量不一致", failure);
  if (ticks.size() == 5) {
    for (std::size_t index = 0; index < ticks.size(); ++index) {
      Check(
          ticks[index].feed_seq_num == index + 1,
          "重启后 Tick 顺序不一致", failure);
    }
  }

  feedhub::FeedCheckpoint checkpoint;
  bool found = false;
  Check(
      store.ReadCheckpoint("feed-real", &checkpoint, &found) &&
          found && checkpoint.last_feed_seq_num == 50,
      "重启后断点不一致", failure);
}

TEST(RaftKvMarketKvClientIntegrationTest,
     PersistsMarketDataThroughRealRaftKvRestart) {
  EXPECT_THROW(
      feedhub::RaftKvMarketKvClient(nullptr),
      std::invalid_argument);

  TempDir directory;
  std::string failure = RunRealRaftKvPhase(
      directory.path(), WriteMarketData);
  ASSERT_TRUE(failure.empty()) << failure;

  failure = RunRealRaftKvPhase(
      directory.path(), VerifyPersistedMarketData);
  EXPECT_TRUE(failure.empty()) << failure;
}

}  // namespace
