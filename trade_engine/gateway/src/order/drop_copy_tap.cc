#include "gateway/order/drop_copy_tap.h"

#include <limits>
#include <stdexcept>

namespace gateway::order {

DropCopyTap::DropCopyTap(ReportPoller poll, DropCopySink sink)
    : poll_(std::move(poll)), sink_(std::move(sink)) {
  if (!poll_ || !sink_) {
    throw std::invalid_argument("Drop Copy 来源和审计接收端不能为空");
  }
}

DropCopyPollStatus DropCopyTap::PollOne() {
  if (delivered_sequence_ ==
      std::numeric_limits<std::uint64_t>::max()) {
    return DropCopyPollStatus::kSequenceExhausted;
  }

  if (!pending_.has_value()) {
    trading::MatchEvent event;
    const DropCopySourceStatus source_status = poll_(event);
    if (source_status == DropCopySourceStatus::kOverrun) {
      return DropCopyPollStatus::kSourceOverrun;
    }
    if (source_status == DropCopySourceStatus::kEmpty) {
      return DropCopyPollStatus::kEmpty;
    }
    // 先从总线取出的记录转为本地下一条待确认记录，背压时不会丢单。
    pending_.emplace(
        DropCopyRecord{
            .sequence = delivered_sequence_ + 1,
            .event = std::move(event),
        });
  }

  if (!sink_(*pending_)) {
    return DropCopyPollStatus::kBackpressured;
  }
  ++delivered_sequence_;
  pending_.reset();
  return DropCopyPollStatus::kDelivered;
}

std::size_t DropCopyTap::Drain(std::size_t max_records) {
  std::size_t delivered = 0;
  while (delivered < max_records) {
    const DropCopyPollStatus status = PollOne();
    if (status != DropCopyPollStatus::kDelivered) {
      break;
    }
    ++delivered;
  }
  return delivered;
}

}  // namespace gateway::order
