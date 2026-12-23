#pragma once

#include <cstddef>

#include "matchcore/engine/egress_router.h"

namespace raftpd {
class IdAllocator;
}

namespace matchcore {

// 将 RaftPD 连续号段分配器适配为 Egress 使用的成交号来源。
class RaftPDTradeIdRangeAdapter final : public TradeIdRangeAllocator {
 public:
  explicit RaftPDTradeIdRangeAdapter(
      raftpd::IdAllocator& allocator) noexcept;

  // 申请至少 min_count 个连续成交号；失败时不修改 output。
  bool Acquire(std::size_t min_count, TradeIdRange& output) override;

 private:
  raftpd::IdAllocator& allocator_;
  trading::TradeId last_allocated_id_{0};
};

}  // namespace matchcore
