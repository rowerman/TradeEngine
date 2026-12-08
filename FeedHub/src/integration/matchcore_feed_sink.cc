#include "feedhub/integration/matchcore_feed_sink.h"

#include <stdexcept>
#include <utility>

namespace feedhub {

MatchCoreFeedSinkAdapter::MatchCoreFeedSinkAdapter(std::size_t capacity)
    : queue_(capacity) {
  if (capacity == 0) {
    throw std::invalid_argument("行情入口队列容量不能为 0");
  }
}

void MatchCoreFeedSinkAdapter::PublishMarketFeed(
    const trading::MarketFeedFrame& frame) {
  std::unique_lock lock{mutex_};
  not_full_.wait(lock, [this] {
    return closed_ || size_ < queue_.size();
  });
  if (closed_) {
    return;
  }

  // Publish 返回前完成值复制，不保留 Egress 栈上的帧引用。
  queue_[(head_ + size_) % queue_.size()] = frame;
  ++size_;
  not_empty_.notify_one();
}

bool MatchCoreFeedSinkAdapter::TryPop(trading::MarketFeedFrame& frame) {
  {
    std::lock_guard lock{mutex_};
    if (size_ == 0) {
      return false;
    }
    frame = queue_[head_];
    head_ = (head_ + 1) % queue_.size();
    --size_;
  }
  not_full_.notify_one();
  return true;
}

std::optional<trading::MarketFeedFrame> MatchCoreFeedSinkAdapter::WaitPop() {
  trading::MarketFeedFrame frame;
  {
    std::unique_lock lock{mutex_};
    not_empty_.wait(lock, [this] { return closed_ || size_ != 0; });
    if (size_ == 0) {
      return std::nullopt;
    }
    frame = queue_[head_];
    head_ = (head_ + 1) % queue_.size();
    --size_;
  }
  not_full_.notify_one();
  return frame;
}

void MatchCoreFeedSinkAdapter::Close() {
  {
    std::lock_guard lock{mutex_};
    closed_ = true;
  }
  not_empty_.notify_all();
  not_full_.notify_all();
}

std::size_t MatchCoreFeedSinkAdapter::capacity() const {
  std::lock_guard lock{mutex_};
  return queue_.size();
}

std::size_t MatchCoreFeedSinkAdapter::size() const {
  std::lock_guard lock{mutex_};
  return size_;
}

bool MatchCoreFeedSinkAdapter::empty() const {
  std::lock_guard lock{mutex_};
  return size_ == 0;
}

}  // namespace feedhub

