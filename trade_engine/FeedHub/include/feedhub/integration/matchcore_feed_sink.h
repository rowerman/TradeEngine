#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <vector>

#include "matchcore/engine/egress_router.h"
#include "trading_common/events.h"

namespace feedhub {

inline constexpr std::size_t kDefaultMarketFeedQueueCapacity = 8192;

// 将 MatchCore Egress 行情帧复制到有界阻塞队列。
class MatchCoreFeedSinkAdapter final : public matchcore::MarketFeedSink {
 public:
  explicit MatchCoreFeedSinkAdapter(
      std::size_t capacity = kDefaultMarketFeedQueueCapacity);

  MatchCoreFeedSinkAdapter(const MatchCoreFeedSinkAdapter&) = delete;
  MatchCoreFeedSinkAdapter& operator=(
      const MatchCoreFeedSinkAdapter&) = delete;
  MatchCoreFeedSinkAdapter(MatchCoreFeedSinkAdapter&&) = delete;
  MatchCoreFeedSinkAdapter& operator=(MatchCoreFeedSinkAdapter&&) = delete;

  // 入口满时阻塞；关闭后调用的帧不再接收。
  void PublishMarketFeed(const trading::MarketFeedFrame& frame) override;

  // 非阻塞读取一帧，队列为空时返回 false。
  [[nodiscard]] bool TryPop(trading::MarketFeedFrame& frame);

  // 阻塞读取一帧；关闭且已排空时返回空。
  [[nodiscard]] std::optional<trading::MarketFeedFrame> WaitPop();

  // 唤醒等待线程；关闭后仍可读取已入队帧。
  void Close();

  [[nodiscard]] std::size_t capacity() const;
  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] bool empty() const;

 private:
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::condition_variable not_full_;
  std::vector<trading::MarketFeedFrame> queue_;
  std::size_t head_{0};
  std::size_t size_{0};
  bool closed_{false};
};

}  // namespace feedhub

