#include "matchcore/ha/leader_lease_client.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace matchcore::ha {
namespace {

class FakeLeaseTransport final : public LeaseRpcTransport {
 public:
  explicit FakeLeaseTransport(std::string leader_endpoint,
                              std::uint64_t* clock_ms)
      : leader_endpoint_(std::move(leader_endpoint)),
        clock_ms_(clock_ms) {}

  void SetLeaderEndpoint(std::string endpoint) {
    std::lock_guard<std::mutex> lock(mutex_);
    leader_endpoint_ = std::move(endpoint);
  }

  void SetForceNextEpoch(std::uint64_t epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    forced_epoch_ = epoch;
  }

  void SetRejectRenew(bool reject) {
    std::lock_guard<std::mutex> lock(mutex_);
    reject_renew_ = reject;
  }

  int renew_count() const {
    return renew_count_.load(std::memory_order_acquire);
  }

  LeaseRpcResult Acquire(
      const std::string& endpoint,
      const std::string& group_id,
      const std::string& owner_id,
      std::uint64_t lease_ttl_ms,
      std::uint64_t) override {
    std::lock_guard<std::mutex> lock(mutex_);
    LeaseRpcResult result;
    result.transport_ok = true;
    if (endpoint != leader_endpoint_) {
      result.not_leader = true;
      result.leader_hint = leader_endpoint_;
      result.error = "NotLeader";
      return result;
    }

    const std::uint64_t now_ms = *clock_ms_;
    auto& state = leases_[group_id];
    if (state.term_epoch > 0 && state.expires_at_ms > now_ms &&
        state.owner_id != owner_id) {
      result.accepted = false;
      result.owner_id = state.owner_id;
      result.term_epoch = state.term_epoch;
      result.expires_at_ms = state.expires_at_ms;
      return result;
    }

    state.owner_id = owner_id;
    state.term_epoch =
        forced_epoch_ > 0 ? forced_epoch_ : state.term_epoch + 1;
    forced_epoch_ = 0;
    state.expires_at_ms = now_ms + lease_ttl_ms;

    result.accepted = true;
    result.owner_id = state.owner_id;
    result.term_epoch = state.term_epoch;
    result.expires_at_ms = state.expires_at_ms;
    return result;
  }

  LeaseRpcResult Renew(
      const std::string& endpoint,
      const std::string& group_id,
      const std::string& owner_id,
      std::uint64_t term_epoch,
      std::uint64_t lease_ttl_ms,
      std::uint64_t) override {
    renew_count_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(mutex_);
    LeaseRpcResult result;
    result.transport_ok = true;
    if (endpoint != leader_endpoint_) {
      result.not_leader = true;
      result.leader_hint = leader_endpoint_;
      result.error = "NotLeader";
      return result;
    }

    const std::uint64_t now_ms = *clock_ms_;
    const auto found = leases_.find(group_id);
    if (reject_renew_ || found == leases_.end() ||
        found->second.owner_id != owner_id ||
        found->second.term_epoch != term_epoch ||
        found->second.expires_at_ms <= now_ms) {
      result.accepted = false;
      if (found != leases_.end()) {
        result.owner_id = found->second.owner_id;
        result.term_epoch = found->second.term_epoch;
        result.expires_at_ms = found->second.expires_at_ms;
      }
      return result;
    }

    found->second.expires_at_ms = now_ms + lease_ttl_ms;
    result.accepted = true;
    result.owner_id = owner_id;
    result.term_epoch = term_epoch;
    result.expires_at_ms = found->second.expires_at_ms;
    return result;
  }

 private:
  struct LeaseEntry {
    std::string owner_id;
    std::uint64_t term_epoch{0};
    std::uint64_t expires_at_ms{0};
  };

  mutable std::mutex mutex_;
  std::string leader_endpoint_;
  std::uint64_t* clock_ms_;
  std::uint64_t forced_epoch_{0};
  bool reject_renew_{false};
  std::atomic<int> renew_count_{0};
  std::unordered_map<std::string, LeaseEntry> leases_;
};

TEST(LeaderLeaseClientTest,
     FollowsLeaderHintAndEnforcesMonotonicTakeoverEpoch) {
  std::uint64_t now_ms = 10'000;
  auto transport =
      std::make_shared<FakeLeaseTransport>("127.0.0.1:2002", &now_ms);
  std::uint64_t node1_lost_epoch = 0;

  LeaderLeaseClient node1(
      LeaderLeaseClientConfig{
          .endpoints = {"127.0.0.1:2001", "127.0.0.1:2002"},
          .owner_id = "match-a",
          .lease_ttl_ms = 500,
          .renew_interval_ms = 100,
          .rpc_timeout_ms = 200,
          .on_lease_lost =
              [&](std::uint64_t epoch) { node1_lost_epoch = epoch; },
          .clock_ms = [&] { return now_ms; },
      },
      transport);
  LeaderLeaseClient node2(
      LeaderLeaseClientConfig{
          .endpoints = {"127.0.0.1:2001", "127.0.0.1:2002"},
          .owner_id = "match-b",
          .lease_ttl_ms = 500,
          .renew_interval_ms = 100,
          .rpc_timeout_ms = 200,
          .on_lease_lost = nullptr,
          .clock_ms = [&] { return now_ms; },
      },
      transport);

  EXPECT_TRUE(node1.TryAcquireLeadership("shard-0"));
  EXPECT_TRUE(node1.IsLeader());
  EXPECT_EQ(node1.CurrentEpoch(), 1U);
  EXPECT_EQ(node1.GroupId(), "shard-0");

  // 租约未过期时，备节点抢主失败。
  EXPECT_FALSE(node2.TryAcquireLeadership("shard-0"));
  EXPECT_FALSE(node2.IsLeader());
  EXPECT_EQ(node2.CurrentEpoch(), 0U);

  // 续约推进过期时间，超过原期限后 node1 仍为 leader。
  now_ms += 300;
  EXPECT_TRUE(node1.RenewLease());
  now_ms += 300;
  EXPECT_TRUE(node1.IsLeader());

  // 租约过期后，node1 自动失去主权，node2 抢主并获得严格递增 epoch。
  now_ms += 250;
  EXPECT_FALSE(node1.IsLeader());
  EXPECT_TRUE(node2.TryAcquireLeadership("shard-0"));
  EXPECT_TRUE(node2.IsLeader());
  EXPECT_EQ(node2.CurrentEpoch(), 2U);

  // node1 再尝试续约会被拒并触发 on_lease_lost 回调。
  EXPECT_FALSE(node1.RenewLease());
  EXPECT_EQ(node1_lost_epoch, 1U);

  // 即使服务端返回回退 epoch，客户端也会拒绝。
  now_ms += 600;
  transport->SetForceNextEpoch(1);
  EXPECT_FALSE(node1.TryAcquireLeadership("shard-0"));
  EXPECT_FALSE(node1.IsLeader());
}

TEST(LeaderLeaseClientTest, AutoRenewRunsAndStopsOnRejection) {
  std::uint64_t now_ms = 50'000;
  auto transport =
      std::make_shared<FakeLeaseTransport>("127.0.0.1:2001", &now_ms);
  std::atomic<std::uint64_t> lost_epoch{0};

  LeaderLeaseClient node(
      LeaderLeaseClientConfig{
          .endpoints = {"127.0.0.1:2001"},
          .owner_id = "match-a",
          .lease_ttl_ms = 1000,
          .renew_interval_ms = 20,
          .rpc_timeout_ms = 200,
          .on_lease_lost =
              [&](std::uint64_t epoch) {
                lost_epoch.store(epoch, std::memory_order_release);
              },
          .clock_ms = [&] { return now_ms; },
      },
      transport);

  ASSERT_TRUE(node.TryAcquireLeadership("shard-1"));
  node.StartAutoRenew();
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  EXPECT_GE(transport->renew_count(), 1);
  EXPECT_TRUE(node.IsLeader());

  transport->SetRejectRenew(true);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (lost_epoch.load(std::memory_order_acquire) == 0 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  node.StopAutoRenew();
  EXPECT_EQ(lost_epoch.load(std::memory_order_acquire), 1U);
  EXPECT_FALSE(node.IsLeader());
}

}  // namespace
}  // namespace matchcore::ha
