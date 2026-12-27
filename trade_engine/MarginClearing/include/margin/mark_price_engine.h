#pragma once

#include <cstdint>

#include "margin/types.h"

namespace margin {

struct MarkPriceConfig {
  Bps ewma_alpha_bps{2000};  // (0, kBpsScale]
  Bps max_basis_bps{500};    // [0, kBpsScale)

  [[nodiscard]] constexpr bool IsValid() const noexcept {
    return ewma_alpha_bps > 0 && ewma_alpha_bps <= kBpsScale &&
           max_basis_bps >= 0 && max_basis_bps < kBpsScale;
  }
};

enum class [[nodiscard]] MarkPriceStatus : std::uint8_t {
  kOk = 0,
  kInvalidConfig,
  kInvalidPrice,
  kOverflow,
};

struct MarkPriceUpdate {
  MarkPriceStatus status{MarkPriceStatus::kOk};
  Price mark_price{0};
  Price index_price{0};
  Price last_price{0};
  Price ewma_basis{0};
  Price clamped_basis{0};
};

// Computes median(index_price, last_price, index_price + clamp(ewma_basis)).
// The index price itself is never rate-limited so real index gaps propagate
// immediately; only the basis (last - index) is clamped before EWMA smoothing
// so an isolated last_price spike cannot poison the basis estimate.
class MarkPriceEngine {
 public:
  explicit MarkPriceEngine(MarkPriceConfig config = MarkPriceConfig{}) noexcept
      : config_(config) {}

  [[nodiscard]] MarkPriceUpdate Update(Price index_price,
                                       Price last_price) noexcept;

  [[nodiscard]] bool initialized() const noexcept { return initialized_; }
  [[nodiscard]] Price last_mark_price() const noexcept {
    return last_mark_price_;
  }
  [[nodiscard]] Price last_index_price() const noexcept {
    return last_index_price_;
  }
  [[nodiscard]] Price ewma_basis() const noexcept { return ewma_basis_; }
  [[nodiscard]] const MarkPriceConfig& config() const noexcept {
    return config_;
  }
  void Reset() noexcept;

 private:
  MarkPriceConfig config_{};
  Price last_mark_price_{0};
  Price last_index_price_{0};
  Price ewma_basis_{0};
  bool initialized_{false};
};

}  // namespace margin
