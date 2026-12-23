#include "matchcore/ha/leader_lease_client.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace matchcore::ha {
namespace {

std::uint64_t SystemNowMs() noexcept {
  const auto now = std::chrono::system_clock::now();
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          now.time_since_epoch())
          .count();
  return elapsed < 0 ? 0U : static_cast<std::uint64_t>(elapsed);
}

void AppendUnique(std::vector<std::string>* target,
                  const std::string& endpoint) {
  if (endpoint.empty()) {
    return;
  }
  if (std::find(target->begin(), target->end(), endpoint) ==
      target->end()) {
    target->push_back(endpoint);
  }
}

}  // namespace

LeaderLeaseClient::LeaderLeaseClient(
    LeaderLeaseClientConfig config,
    std::shared_ptr<LeaseRpcTransport> transport)
    : config_(std::move(config)),
      transport_(std::move(transport)) {}

LeaderLeaseClient::~LeaderLeaseClient() {
  StopAutoRenew();
}

bool LeaderLeaseClient::TryAcquireLeadership(std::string_view group_id) {
  if (!transport_ || group_id.empty() || config_.owner_id.empty() ||
      config_.lease_ttl_ms == 0 || config_.endpoints.empty()) {
    return false;
  }

  std::string preferred_hint;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    preferred_hint = leader_hint_;
  }

  const std::string group_str(group_id);
  std::vector<std::string> candidates =
      BuildCandidateEndpoints(preferred_hint);
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const std::string endpoint = candidates[i];
    const LeaseRpcResult result = transport_->Acquire(
        endpoint, group_str, config_.owner_id,
        config_.lease_ttl_ms, config_.rpc_timeout_ms);

    if (!result.leader_hint.empty()) {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        leader_hint_ = result.leader_hint;
      }
      AppendUnique(&candidates, result.leader_hint);
    }

    if (!result.transport_ok || result.not_leader) {
      continue;
    }

    if (!result.accepted) {
      std::lock_guard<std::mutex> lock(state_mutex_);
      leader_hint_ = endpoint;
      return false;
    }

    // 校验返回的 Fencing Token 必须严格递增，防止旧响应回退 epoch。
    const std::uint64_t previous_epoch =
        current_epoch_.load(std::memory_order_acquire);
    if (result.term_epoch == 0 ||
        result.term_epoch <= previous_epoch) {
      return false;
    }

    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      group_id_ = group_str;
      leader_hint_ = endpoint;
      expires_at_ms_.store(
          result.expires_at_ms, std::memory_order_release);
      current_epoch_.store(
          result.term_epoch, std::memory_order_release);
      is_leader_.store(true, std::memory_order_release);
    }
    return true;
  }

  return false;
}

bool LeaderLeaseClient::RenewLease() {
  if (!transport_ || !is_leader_.load(std::memory_order_acquire)) {
    return false;
  }

  std::string group_str;
  std::string preferred_hint;
  std::uint64_t epoch = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!is_leader_.load(std::memory_order_relaxed)) {
      return false;
    }
    group_str = group_id_;
    preferred_hint = leader_hint_;
    epoch = current_epoch_.load(std::memory_order_relaxed);
  }

  std::vector<std::string> candidates =
      BuildCandidateEndpoints(preferred_hint);
  bool explicitly_rejected = false;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const std::string endpoint = candidates[i];
    const LeaseRpcResult result = transport_->Renew(
        endpoint, group_str, config_.owner_id, epoch,
        config_.lease_ttl_ms, config_.rpc_timeout_ms);

    if (!result.leader_hint.empty()) {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        leader_hint_ = result.leader_hint;
      }
      AppendUnique(&candidates, result.leader_hint);
    }

    if (!result.transport_ok || result.not_leader) {
      continue;
    }

    if (result.accepted && result.term_epoch == epoch) {
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (is_leader_.load(std::memory_order_relaxed) &&
          current_epoch_.load(std::memory_order_relaxed) == epoch) {
        leader_hint_ = endpoint;
        expires_at_ms_.store(
            result.expires_at_ms, std::memory_order_release);
        return true;
      }
      return false;
    }

    explicitly_rejected = true;
    break;
  }

  // 服务端明确拒绝或本地租约时间窗口已到期时，立即撤回主节点身份。
  const std::uint64_t expires_at_ms =
      expires_at_ms_.load(std::memory_order_acquire);
  if (explicitly_rejected || NowMs() >= expires_at_ms) {
    LoseLeadership(epoch);
  }
  return false;
}

void LeaderLeaseClient::StartAutoRenew() {
  std::lock_guard<std::mutex> lock(renew_mutex_);
  if (auto_renew_running_) {
    return;
  }
  auto_renew_running_ = true;
  renew_thread_ = std::thread([this] { AutoRenewLoop(); });
}

void LeaderLeaseClient::StopAutoRenew() {
  {
    std::lock_guard<std::mutex> lock(renew_mutex_);
    if (!auto_renew_running_) {
      return;
    }
    auto_renew_running_ = false;
  }
  renew_cv_.notify_all();
  if (renew_thread_.joinable()) {
    renew_thread_.join();
  }
}

void LeaderLeaseClient::StepDown() {
  const std::uint64_t epoch =
      current_epoch_.load(std::memory_order_acquire);
  if (is_leader_.load(std::memory_order_acquire)) {
    LoseLeadership(epoch);
  }
}

std::uint64_t LeaderLeaseClient::CurrentEpoch() const noexcept {
  return current_epoch_.load(std::memory_order_acquire);
}

bool LeaderLeaseClient::IsLeader() const noexcept {
  if (!is_leader_.load(std::memory_order_acquire)) {
    return false;
  }
  return NowMs() < expires_at_ms_.load(std::memory_order_acquire);
}

std::string LeaderLeaseClient::GroupId() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return group_id_;
}

std::uint64_t LeaderLeaseClient::NowMs() const noexcept {
  if (config_.clock_ms) {
    return config_.clock_ms();
  }
  return SystemNowMs();
}

std::vector<std::string> LeaderLeaseClient::BuildCandidateEndpoints(
    const std::string& preferred_hint) const {
  std::vector<std::string> candidates;
  candidates.reserve(config_.endpoints.size() + 1);
  AppendUnique(&candidates, preferred_hint);
  for (const std::string& endpoint : config_.endpoints) {
    AppendUnique(&candidates, endpoint);
  }
  return candidates;
}

void LeaderLeaseClient::LoseLeadership(std::uint64_t expected_epoch) {
  bool lost = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (is_leader_.load(std::memory_order_relaxed) &&
        current_epoch_.load(std::memory_order_relaxed) ==
            expected_epoch) {
      is_leader_.store(false, std::memory_order_release);
      expires_at_ms_.store(0, std::memory_order_release);
      lost = true;
    }
  }
  // 回调在锁外执行，避免业务回调重入 LeaderLeaseClient 时死锁。
  if (lost && config_.on_lease_lost) {
    config_.on_lease_lost(expected_epoch);
  }
}

void LeaderLeaseClient::AutoRenewLoop() {
  const std::uint64_t interval_ms =
      std::max<std::uint64_t>(10, config_.renew_interval_ms);
  std::unique_lock<std::mutex> lock(renew_mutex_);
  while (auto_renew_running_) {
    renew_cv_.wait_for(
        lock, std::chrono::milliseconds(interval_ms),
        [this] { return !auto_renew_running_; });
    if (!auto_renew_running_) {
      break;
    }
    lock.unlock();
    if (is_leader_.load(std::memory_order_acquire)) {
      static_cast<void>(RenewLease());
    }
    lock.lock();
  }
}

}  // namespace matchcore::ha
