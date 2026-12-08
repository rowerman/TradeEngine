#include "matchcore/integration/raft_trade_id_adapter.h"

#include <cstdint>
#include <limits>

#include "raftpd/metadata/id_allocator.h"

namespace matchcore {

RaftPDTradeIdRangeAdapter::RaftPDTradeIdRangeAdapter(
    raftpd::IdAllocator& allocator) noexcept
    : allocator_(allocator) {}

bool RaftPDTradeIdRangeAdapter::Acquire(std::size_t min_count,
                                        TradeIdRange& output) {
  if (min_count == 0 ||
      min_count > std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }

  std::uint64_t first_id = 0;
  std::uint64_t last_id = 0;
  const auto status = allocator_.AllocateRange(
      static_cast<std::uint32_t>(min_count), &first_id, &last_id);
  if (!status.ok()) {
    return false;
  }

  // 拒绝无效、长度不符或相对上一成功号段回退的范围。
  if (first_id == 0 || last_id < first_id ||
      last_id - first_id + 1 != min_count ||
      (last_allocated_id_ != 0 && first_id <= last_allocated_id_)) {
    return false;
  }

  output = {
      .first = first_id,
      .last = last_id,
  };
  last_allocated_id_ = last_id;
  return true;
}

}  // namespace matchcore
