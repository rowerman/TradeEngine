#pragma once

#include "matchcore/ha/leader_lease_client.h"

namespace matchcore::ha {

// 基于 RaftPD 自定义帧 RPC 协议的真实租约传输实现。
class RaftPdLeaseRpcTransport final : public LeaseRpcTransport {
 public:
  RaftPdLeaseRpcTransport() = default;
  ~RaftPdLeaseRpcTransport() override = default;

  LeaseRpcResult Acquire(
      const std::string& endpoint,
      const std::string& group_id,
      const std::string& owner_id,
      std::uint64_t lease_ttl_ms,
      std::uint64_t timeout_ms) override;

  LeaseRpcResult Renew(
      const std::string& endpoint,
      const std::string& group_id,
      const std::string& owner_id,
      std::uint64_t term_epoch,
      std::uint64_t lease_ttl_ms,
      std::uint64_t timeout_ms) override;
};

}  // namespace matchcore::ha
