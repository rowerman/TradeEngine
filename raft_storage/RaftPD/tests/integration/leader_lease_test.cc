#include "matchcore/ha/leader_lease_client.h"
#include "matchcore/ha/raftpd_lease_transport.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "raftkv/net/event_loop.h"
#include "raftpd/server/pd_config.h"
#include "raftpd/server/pd_server.h"

namespace raftpd {
namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;
namespace fs = std::filesystem;

class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/raftpd-lease-test-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TempDir() {
    std::error_code error;
    fs::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  std::string Path(const std::string& name) const {
    return path_ + "/" + name;
  }

 private:
  std::string path_;
};

std::vector<uint16_t> AllocatePorts(size_t count) {
  std::vector<int> sockets;
  std::vector<uint16_t> ports;
  for (size_t i = 0; i < count; ++i) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      throw std::runtime_error("socket failed");
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) != 0) {
      ::close(fd);
      throw std::runtime_error("bind failed");
    }
    socklen_t length = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address),
                      &length) != 0) {
      ::close(fd);
      throw std::runtime_error("getsockname failed");
    }
    sockets.push_back(fd);
    ports.push_back(ntohs(address.sin_port));
  }
  for (int fd : sockets) {
    ::close(fd);
  }
  return ports;
}

std::string Endpoint(uint16_t port) {
  return "127.0.0.1:" + std::to_string(port);
}

bool WaitUntil(const std::function<bool()>& predicate,
               milliseconds timeout = milliseconds(10000)) {
  const steady_clock::time_point deadline = steady_clock::now() + timeout;
  while (steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(milliseconds(25));
  }
  return predicate();
}

class LoopRunner {
 public:
  LoopRunner() {
    std::promise<raftkv::EventLoop*> ready;
    std::future<raftkv::EventLoop*> future = ready.get_future();
    thread_ = std::thread([&ready] {
      raftkv::EventLoop loop;
      ready.set_value(&loop);
      loop.Loop();
    });
    loop_ = future.get();
  }

  ~LoopRunner() {
    if (!thread_.joinable()) {
      return;
    }
    raftkv::EventLoop* loop = loop_;
    loop_->RunInLoop([loop] { loop->Quit(); });
    thread_.join();
  }

  LoopRunner(const LoopRunner&) = delete;
  LoopRunner& operator=(const LoopRunner&) = delete;

  raftkv::EventLoop* loop() const { return loop_; }

  void RunSync(const std::function<void()>& callback) {
    std::promise<void> done;
    std::future<void> future = done.get_future();
    loop_->RunInLoop([&callback, &done] {
      callback();
      done.set_value();
    });
    future.get();
  }

 private:
  raftkv::EventLoop* loop_ = nullptr;
  std::thread thread_;
};

class ServerNode {
 public:
  explicit ServerNode(PdConfig config) : config_(std::move(config)) {}
  ~ServerNode() { Stop(); }

  ServerNode(const ServerNode&) = delete;
  ServerNode& operator=(const ServerNode&) = delete;

  raftkv::Status Start() {
    raftkv::Status status;
    loop_.RunSync([this, &status] {
      status = PdServer::Create(loop_.loop(), config_, &server_);
      if (status.ok()) {
        status = server_->Start();
      }
    });
    return status;
  }

  void Stop() {
    if (server_ == nullptr) {
      return;
    }
    loop_.RunSync([this] {
      if (server_ != nullptr) {
        server_->Stop();
        server_.reset();
      }
    });
  }

  PdServer* server() const { return server_.get(); }

 private:
  PdConfig config_;
  LoopRunner loop_;
  std::unique_ptr<PdServer> server_;
};

PdConfig MakeConfig(uint64_t node_id, uint16_t port,
                    const std::string& data_dir,
                    std::vector<PdPeer> peers) {
  PdConfig config;
  config.node_id = node_id;
  config.listen_address = Endpoint(port);
  config.pd_peers = std::move(peers);
  config.data_dir = data_dir;
  config.max_replicas = 3;
  config.schedule_interval_ms = 20;
  config.max_pending_operators = 64;
  config.tso_lease_window_ms = 3000;
  config.balance_tolerance = 1;
  config.max_region_size_bytes = 1024;
  config.max_region_write_qps = 0;
  return config;
}

int FindLeader(const std::vector<std::unique_ptr<ServerNode>>& nodes,
               int excluded = -1) {
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (static_cast<int>(i) == excluded || nodes[i]->server() == nullptr) {
      continue;
    }
    const raftkv::RaftNodeStatus status =
        nodes[i]->server()->GetRaftStatus();
    if (status.running && status.role == raftkv::Role::kLeader) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

TEST(LeaderLeaseClusterTest,
     ThreeNodePdFailoverGrantsStrictlyMonotonicEpoch) {
  TempDir temp;
  const std::vector<uint16_t> ports = AllocatePorts(3);
  std::vector<PdPeer> peers;
  std::vector<std::string> endpoints;
  for (size_t i = 0; i < ports.size(); ++i) {
    const std::string ep = Endpoint(ports[i]);
    peers.push_back(PdPeer{static_cast<uint64_t>(i + 1), ep});
    endpoints.push_back(ep);
  }

  std::vector<std::unique_ptr<ServerNode>> nodes;
  for (size_t i = 0; i < ports.size(); ++i) {
    nodes.push_back(std::make_unique<ServerNode>(MakeConfig(
        static_cast<uint64_t>(i + 1), ports[i],
        temp.Path("pd-" + std::to_string(i + 1)), peers)));
    ASSERT_TRUE(nodes.back()->Start().ok());
  }

  ASSERT_TRUE(WaitUntil([&] { return FindLeader(nodes) >= 0; }));
  const int initial_pd_leader = FindLeader(nodes);
  ASSERT_GE(initial_pd_leader, 0);

  auto transport = std::make_shared<matchcore::ha::RaftPdLeaseRpcTransport>();
  std::atomic<uint64_t> primary_lost_epoch{0};

  matchcore::ha::LeaderLeaseClientConfig primary_cfg;
  primary_cfg.endpoints = endpoints;
  primary_cfg.owner_id = "match-primary";
  primary_cfg.lease_ttl_ms = 600;
  primary_cfg.renew_interval_ms = 150;
  primary_cfg.rpc_timeout_ms = 1000;
  primary_cfg.on_lease_lost = [&](uint64_t epoch) {
    primary_lost_epoch.store(epoch, std::memory_order_release);
  };
  matchcore::ha::LeaderLeaseClient primary(primary_cfg, transport);

  matchcore::ha::LeaderLeaseClientConfig standby_cfg;
  standby_cfg.endpoints = endpoints;
  standby_cfg.owner_id = "match-standby";
  standby_cfg.lease_ttl_ms = 600;
  standby_cfg.renew_interval_ms = 150;
  standby_cfg.rpc_timeout_ms = 1000;
  matchcore::ha::LeaderLeaseClient standby(standby_cfg, transport);

  // 主节点通过真实 3 节点 RaftPD 集群获取租约，epoch 为 1。
  ASSERT_TRUE(primary.TryAcquireLeadership("match-shard-0"));
  EXPECT_TRUE(primary.IsLeader());
  EXPECT_EQ(primary.CurrentEpoch(), 1U);

  // 租约有效期内，备节点无法抢主。
  EXPECT_FALSE(standby.TryAcquireLeadership("match-shard-0"));
  EXPECT_FALSE(standby.IsLeader());

  // 开启自动续约并跨越初始 TTL，主节点仍保持租约。
  primary.StartAutoRenew();
  std::this_thread::sleep_for(milliseconds(800));
  EXPECT_TRUE(primary.IsLeader());
  EXPECT_FALSE(standby.TryAcquireLeadership("match-shard-0"));

  // 模拟主节点停止续约 + 当前 RaftPD Leader 宕机。
  primary.StopAutoRenew();
  nodes[static_cast<size_t>(initial_pd_leader)]->Stop();

  // 等待剩余两个 PD 节点选出新 Leader。
  ASSERT_TRUE(WaitUntil(
      [&] { return FindLeader(nodes, initial_pd_leader) >= 0; },
      milliseconds(10000)));

  // 等待旧租约过期后，备节点从新 PD Leader 抢主成功且 term_epoch 严格递增。
  ASSERT_TRUE(WaitUntil(
      [&] { return standby.TryAcquireLeadership("match-shard-0"); },
      milliseconds(5000)));
  EXPECT_TRUE(standby.IsLeader());
  EXPECT_GT(standby.CurrentEpoch(), primary.CurrentEpoch());
  EXPECT_EQ(standby.CurrentEpoch(), 2U);

  // 旧主再次续约必须被拒绝并触发失租回调。
  EXPECT_FALSE(primary.RenewLease());
  EXPECT_EQ(primary_lost_epoch.load(std::memory_order_acquire), 1U);
  EXPECT_FALSE(primary.IsLeader());

  for (auto& node : nodes) {
    node->Stop();
  }
}

}  // namespace
}  // namespace raftpd
