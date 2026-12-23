#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace common_ds {

// 线程安全的浮点令牌桶；容量耗尽后按固定速率补充。
class ThreadSafeTokenBucket {
 public:
  using Clock = std::chrono::steady_clock;
  using NowFunction = std::function<Clock::time_point()>;

  ThreadSafeTokenBucket(std::size_t capacity,
                        double refill_per_second,
                        NowFunction now = Clock::now)
      : capacity_(capacity),
        refill_per_second_(refill_per_second),
        now_(std::move(now)),
        tokens_(static_cast<double>(capacity)) {
    if (capacity_ == 0) {
      throw std::invalid_argument("令牌桶容量不能为 0");
    }
    if (!std::isfinite(refill_per_second_) || refill_per_second_ < 0.0) {
      throw std::invalid_argument("令牌桶补充速率无效");
    }
    if (!now_) {
      throw std::invalid_argument("令牌桶时钟不能为空");
    }
    last_refill_ = now_();
  }

  // 尝试获取一个令牌。
  bool Allow() {
    std::lock_guard<std::mutex> lock(mutex_);
    RefillLocked(now_());
    if (tokens_ < 1.0) {
      return false;
    }
    tokens_ -= 1.0;
    return true;
  }

  std::size_t capacity() const noexcept { return capacity_; }

 private:
  void RefillLocked(Clock::time_point now) {
    if (now < last_refill_) {
      last_refill_ = now;
      return;
    }
    if (now == last_refill_) {
      return;
    }

    const double elapsed_seconds =
        std::chrono::duration<double>(now - last_refill_).count();
    tokens_ = std::min(static_cast<double>(capacity_),
                       tokens_ + elapsed_seconds * refill_per_second_);
    last_refill_ = now;
  }

  const std::size_t capacity_;
  const double refill_per_second_;
  const NowFunction now_;

  std::mutex mutex_;
  double tokens_;
  Clock::time_point last_refill_;
};

struct NanotokenBucketConfig {
  std::uint64_t burst_tokens{1000};
  std::uint64_t refill_tokens_per_second{1000};
};

// 单线程整数令牌桶；以纳令牌累计补充量，避免浮点累积误差。
class NanotokenBucket final {
 public:
  explicit NanotokenBucket(NanotokenBucketConfig config)
      : refill_tokens_per_second_(config.refill_tokens_per_second),
        capacity_nanotokens_(CapacityToNanotokens(config.burst_tokens)) {
    if (config.refill_tokens_per_second == 0) {
      throw std::invalid_argument("令牌桶补充速率必须大于 0");
    }
  }

  [[nodiscard]] bool TryConsume(std::uint64_t now_ns) noexcept {
    const std::uint64_t available = TokensAt(now_ns);
    if (!initialized_ || now_ns > last_refill_ns_) {
      last_refill_ns_ = now_ns;
      initialized_ = true;
    }
    if (available < kNanotokensPerToken) {
      available_nanotokens_ = available;
      return false;
    }
    available_nanotokens_ = available - kNanotokensPerToken;
    return true;
  }

  [[nodiscard]] std::uint64_t AvailableTokens(
      std::uint64_t now_ns) const noexcept {
    return TokensAt(now_ns) / kNanotokensPerToken;
  }

 private:
  static constexpr std::uint64_t kNanotokensPerToken = 1'000'000'000ULL;

  [[nodiscard]] static std::uint64_t CapacityToNanotokens(
      std::uint64_t tokens) {
    if (tokens == 0 ||
        tokens > std::numeric_limits<std::uint64_t>::max() /
                     kNanotokensPerToken) {
      throw std::invalid_argument("令牌桶容量超出支持范围");
    }
    return tokens * kNanotokensPerToken;
  }

  [[nodiscard]] std::uint64_t TokensAt(std::uint64_t now_ns) const noexcept {
    if (!initialized_) {
      return capacity_nanotokens_;
    }
    if (now_ns <= last_refill_ns_) {
      return available_nanotokens_;
    }

    const std::uint64_t elapsed_ns = now_ns - last_refill_ns_;
    const std::uint64_t remaining =
        capacity_nanotokens_ - available_nanotokens_;
    if (refill_tokens_per_second_ > remaining / elapsed_ns) {
      return capacity_nanotokens_;
    }
    const std::uint64_t refill = refill_tokens_per_second_ * elapsed_ns;
    return refill >= remaining ? capacity_nanotokens_
                               : available_nanotokens_ + refill;
  }

  std::uint64_t refill_tokens_per_second_;
  std::uint64_t capacity_nanotokens_;
  std::uint64_t available_nanotokens_{0};
  std::uint64_t last_refill_ns_{0};
  bool initialized_{false};
};

}  // namespace common_ds
