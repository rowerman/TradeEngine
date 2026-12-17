#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

#include "trading_common/channel_concepts.h"
#include "trading_common/events.h"

namespace gateway::order {

// 完整回报副本；抄送序号独立于交易序号。
struct DropCopyRecord {
  std::uint64_t sequence{0};
  trading::MatchEvent event;
};

// 返回 false 表示审计端背压，当前记录必须保留并重试。
using DropCopySink = std::function<bool(const DropCopyRecord&)>;

enum class DropCopyPollStatus : std::uint8_t {
  kDelivered,
  kEmpty,
  kBackpressured,
  kSourceOverrun,
  kSequenceExhausted,
};

enum class DropCopySourceStatus : std::uint8_t {
  kRecord,
  kEmpty,
  kOverrun,
};

namespace detail {

template <typename Channel>
concept HasStatusTryRead =
    requires(Channel& channel, trading::MatchEvent& event) {
      channel.TryRead(event);
      requires requires(
          decltype(channel.TryRead(event)) status) {
        status == decltype(channel.TryRead(event))::kOk;
        status == decltype(channel.TryRead(event))::kEmpty;
        status == decltype(channel.TryRead(event))::kOverrun;
      };
    };

}  // namespace detail

// 单线程 Drop Copy 消费者；每个实例必须使用独立回报通道游标。
class DropCopyTap final {
 public:
  using ReportPoller =
      std::function<DropCopySourceStatus(trading::MatchEvent&)>;

  DropCopyTap(ReportPoller poll, DropCopySink sink);

  template <typename ReportChannel>
    requires detail::HasStatusTryRead<ReportChannel> ||
             trading::OrderInputChannel<ReportChannel,
                                        trading::MatchEvent>
  DropCopyTap(ReportChannel& channel, DropCopySink sink)
      : DropCopyTap(
            [&channel](trading::MatchEvent& event) {
              return PollChannel(channel, event);
            },
            std::move(sink)) {}

  DropCopyTap(const DropCopyTap&) = delete;
  DropCopyTap& operator=(const DropCopyTap&) = delete;
  DropCopyTap(DropCopyTap&&) = delete;
  DropCopyTap& operator=(DropCopyTap&&) = delete;

  // 抄送一条回报；审计端背压时下次从同一条记录和序号重试。
  [[nodiscard]] DropCopyPollStatus PollOne();

  // 最多抄送 max_records 条回报，遇到空来源或背压立即返回已交付数量。
  [[nodiscard]] std::size_t Drain(std::size_t max_records = 1024);

  [[nodiscard]] std::uint64_t delivered_sequence() const noexcept {
    return delivered_sequence_;
  }

  [[nodiscard]] bool has_pending_record() const noexcept {
    return pending_.has_value();
  }

 private:
  template <typename ReportChannel>
  [[nodiscard]] static DropCopySourceStatus PollChannel(
      ReportChannel& channel, trading::MatchEvent& event) {
    if constexpr (detail::HasStatusTryRead<ReportChannel>) {
      using Status = decltype(channel.TryRead(event));
      const Status status = channel.TryRead(event);
      if (status == Status::kOk) {
        return DropCopySourceStatus::kRecord;
      }
      if (status == Status::kEmpty) {
        return DropCopySourceStatus::kEmpty;
      }
      return DropCopySourceStatus::kOverrun;
    } else {
      return channel.TryPop(event)
                 ? DropCopySourceStatus::kRecord
                 : DropCopySourceStatus::kEmpty;
    }
  }

  ReportPoller poll_;
  DropCopySink sink_;
  std::optional<DropCopyRecord> pending_;
  std::uint64_t delivered_sequence_{0};
};

}  // namespace gateway::order
