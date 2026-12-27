#pragma once

#include <cstddef>
#include <cstdint>

#include "mm/local_book_mirror.h"

namespace mm {

struct FairValueConfig {
  double ema_alpha{0.1};         // (0, 1] EMA weight for return variance
  double dt_min_sec{0.001};      // 1 ms clamp floor
  double dt_max_sec{10.0};       // 10 s clamp ceiling
  double max_step_var{100.0};    // clamp upper bound on r^2 / dt (s^-1)
  std::size_t warmup_samples{5}; // minimum return observations before warmed up
  bool use_micro_price{true};    // select micro_price (falls back to mid)
};

struct FairValueEstimate {
  double mid_price{0.0};
  double micro_price{0.0};
  double fair_value{0.0};
  double variance_per_sec{0.0};   // sigma_ret^2 in s^-1
  double sigma_per_sqrt_sec{0.0}; // sqrt(variance_per_sec)
  std::size_t sample_count{0};    // number of return updates observed
  bool valid{false};              // top-of-book valid and uncrossed
  bool warmed_up{false};          // sample_count >= warmup_samples
};

// Single-threaded, deterministic mid/micro-price and time-normalized
// log-return variance estimator. All timestamps are supplied by the caller;
// no heap allocations occur after construction.
class FairValueEstimator {
 public:
  explicit FairValueEstimator(FairValueConfig config = {}) noexcept;

  FairValueEstimate Update(const TopOfBook& top, std::uint64_t now_ns) noexcept;

  void Reset() noexcept;

  [[nodiscard]] bool IsWarmedUp() const noexcept {
    return sample_count_ >= config_.warmup_samples;
  }
  [[nodiscard]] double variance_per_sec() const noexcept {
    return variance_per_sec_;
  }
  [[nodiscard]] double sigma_per_sqrt_sec() const noexcept;
  [[nodiscard]] std::size_t sample_count() const noexcept {
    return sample_count_;
  }
  [[nodiscard]] const FairValueConfig& config() const noexcept {
    return config_;
  }

 private:
  FairValueConfig config_;
  bool has_last_{false};
  double last_price_{0.0};
  std::uint64_t last_ts_ns_{0};
  double variance_per_sec_{0.0};
  std::size_t sample_count_{0};
};

}  // namespace mm
