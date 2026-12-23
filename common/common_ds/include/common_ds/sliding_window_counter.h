#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace common_ds {

// 使用 1ms 环形桶统计最近时间窗内的事件数；调用方需保证串行访问。
class SlidingWindowCounter {
 public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  explicit SlidingWindowCounter(
      std::chrono::milliseconds window_size = std::chrono::seconds(1))
      : bucket_count_(ValidateWindow(window_size)), buckets_(bucket_count_) {}

  void Record() { Record(Clock::now()); }

  void Record(TimePoint now) {
    const std::uint64_t bucket_index = BucketIndex(now);
    Bucket& bucket = buckets_[bucket_index % bucket_count_];
    if (!bucket.valid || bucket.index != bucket_index) {
      bucket.index = bucket_index;
      bucket.count = 1;
      bucket.valid = true;
      return;
    }
    if (bucket.count != std::numeric_limits<std::uint64_t>::max()) {
      ++bucket.count;
    }
  }

  std::uint64_t Count() const { return Count(Clock::now()); }

  std::uint64_t Count(TimePoint now) const {
    const std::uint64_t current_index = BucketIndex(now);
    const auto bucket_count = static_cast<std::uint64_t>(bucket_count_);
    const std::uint64_t oldest_index =
        current_index >= bucket_count - 1 ? current_index - (bucket_count - 1)
                                          : 0;

    std::uint64_t total = 0;
    for (const Bucket& bucket : buckets_) {
      if (!bucket.valid || bucket.index < oldest_index ||
          bucket.index > current_index) {
        continue;
      }
      if (std::numeric_limits<std::uint64_t>::max() - total < bucket.count) {
        return std::numeric_limits<std::uint64_t>::max();
      }
      total += bucket.count;
    }
    return total;
  }

  void Reset() noexcept {
    for (Bucket& bucket : buckets_) {
      bucket = Bucket{};
    }
  }

 private:
  struct Bucket {
    std::uint64_t index{0};
    std::uint64_t count{0};
    bool valid{false};
  };

  static std::size_t ValidateWindow(std::chrono::milliseconds window_size) {
    if (window_size <= std::chrono::milliseconds::zero()) {
      throw std::invalid_argument("sliding window must be positive");
    }
    const auto window_count = static_cast<std::uint64_t>(window_size.count());
    if (window_count >
        static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
      throw std::length_error("sliding window is too large");
    }
    return static_cast<std::size_t>(window_count);
  }

  static std::uint64_t BucketIndex(TimePoint now) noexcept {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             now.time_since_epoch())
                             .count();
    return elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0;
  }

  std::size_t bucket_count_;
  std::vector<Bucket> buckets_;
};

}  // namespace common_ds
