#pragma once

#include <cstdint>
#include <limits>
#include <stdexcept>

namespace gateway::order {

struct TokenBucketConfig {
  std::uint64_t burst_tokens{1000};
  std::uint64_t refill_tokens_per_second{1000};
};

// 单线程会话令牌桶；以纳令牌整数累计补充量，避免浮点累积误差。
class TokenBucketRateLimiter final {
 public:
  explicit TokenBucketRateLimiter(TokenBucketConfig config)
      : refill_tokens_per_second_(config.refill_tokens_per_second),
        capacity_nanotokens_(
            CapacityToNanotokens(config.burst_tokens)) {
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
    const std::uint64_t refill =
        refill_tokens_per_second_ * elapsed_ns;
    return refill >= remaining
               ? capacity_nanotokens_
               : available_nanotokens_ + refill;
  }

  std::uint64_t refill_tokens_per_second_;
  std::uint64_t capacity_nanotokens_;
  std::uint64_t available_nanotokens_{0};
  std::uint64_t last_refill_ns_{0};
  bool initialized_{false};
};

}  // namespace gateway::order
