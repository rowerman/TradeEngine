#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace matchcore::ha {

// 单次租约 RPC 调用结果。
struct LeaseRpcResult {
  bool transport_ok{false};
  bool not_leader{false};
  bool accepted{false};
  std::uint64_t term_epoch{0};
  std::uint64_t expires_at_ms{0};
  std::string owner_id;
  std::string leader_hint;
  std::string error;
};

// 租约 RPC 传输抽象，便于隔离网络依赖并支持单测注入。
class LeaseRpcTransport {
 public:
  virtual ~LeaseRpcTransport() = default;

  virtual LeaseRpcResult Acquire(
      const std::string& endpoint,
      const std::string& group_id,
      const std::string& owner_id,
      std::uint64_t lease_ttl_ms,
      std::uint64_t timeout_ms) = 0;

  virtual LeaseRpcResult Renew(
      const std::string& endpoint,
      const std::string& group_id,
      const std::string& owner_id,
      std::uint64_t term_epoch,
      std::uint64_t lease_ttl_ms,
      std::uint64_t timeout_ms) = 0;
};

// 撮合主备租约客户端配置。
struct LeaderLeaseClientConfig {
  std::vector<std::string> endpoints;
  std::string owner_id;
  std::uint64_t lease_ttl_ms{1000};
  std::uint64_t renew_interval_ms{300};
  std::uint64_t rpc_timeout_ms{500};
  std::function<void(std::uint64_t lost_epoch)> on_lease_lost;
  std::function<std::uint64_t()> clock_ms;
};

// 管理撮合分片组主备选主、后台自动续约与单调 Fencing Token。
class LeaderLeaseClient final {
 public:
  LeaderLeaseClient(LeaderLeaseClientConfig config,
                    std::shared_ptr<LeaseRpcTransport> transport);
  ~LeaderLeaseClient();

  LeaderLeaseClient(const LeaderLeaseClient&) = delete;
  LeaderLeaseClient& operator=(const LeaderLeaseClient&) = delete;

  // 向 RaftPD 集群尝试获取指定分片组的主节点租约。
  bool TryAcquireLeadership(std::string_view group_id);

  // 为当前持有的主节点租约续期；失租或被拒绝时触发过期回调。
  bool RenewLease();

  // 启动后台自动续约线程；重复调用幂等。
  void StartAutoRenew();

  // 停止后台自动续约线程；幂等。
  void StopAutoRenew();

  // 主动放弃当前本地主节点租约状态。
  void StepDown();

  // 返回最近获得的单调递增 Fencing Token（term_epoch）。
  [[nodiscard]] std::uint64_t CurrentEpoch() const noexcept;

  // 返回当前实例是否仍持有未过期的有效主节点租约。
  [[nodiscard]] bool IsLeader() const noexcept;

  // 返回当前绑定的分片组 ID。
  [[nodiscard]] std::string GroupId() const;

 private:
  [[nodiscard]] std::uint64_t NowMs() const noexcept;
  [[nodiscard]] std::vector<std::string> BuildCandidateEndpoints(
      const std::string& preferred_hint) const;
  void LoseLeadership(std::uint64_t expected_epoch);
  void AutoRenewLoop();

  LeaderLeaseClientConfig config_;
  std::shared_ptr<LeaseRpcTransport> transport_;

  mutable std::mutex state_mutex_;
  std::string group_id_;
  std::string leader_hint_;

  std::atomic<std::uint64_t> current_epoch_{0};
  std::atomic<std::uint64_t> expires_at_ms_{0};
  std::atomic<bool> is_leader_{false};

  std::mutex renew_mutex_;
  std::condition_variable renew_cv_;
  bool auto_renew_running_{false};
  std::thread renew_thread_;
};

}  // namespace matchcore::ha
