#pragma once

#include <cstdint>
#include <limits>
#include <stdexcept>

namespace feedhub {

enum class GapStatus : std::uint8_t {
  kInOrder,
  kDuplicate,
  kGapDetected,
};

// 单线程序列号检查器；发现缺口后从当前帧之后继续检查。
class GapDetector {
 public:
  explicit GapDetector(std::uint64_t first_expected_seq = 1) {
    if (first_expected_seq == 0) {
      throw std::invalid_argument("首个预期序列号不能为 0");
    }
    expected_seq_ = first_expected_seq;
  }

  [[nodiscard]] GapStatus OnSequence(std::uint64_t seq_num) noexcept {
    if (seq_num < expected_seq_) {
      return GapStatus::kDuplicate;
    }
    if (seq_num == expected_seq_) {
      if (expected_seq_ == std::numeric_limits<std::uint64_t>::max()) {
        if (max_consumed_) {
          return GapStatus::kDuplicate;
        }
        max_consumed_ = true;
      } else {
        ++expected_seq_;
      }
      return GapStatus::kInOrder;
    }

    if (seq_num == std::numeric_limits<std::uint64_t>::max()) {
      expected_seq_ = seq_num;
      max_consumed_ = true;
    } else {
      expected_seq_ = seq_num + 1;
    }
    return GapStatus::kGapDetected;
  }

  [[nodiscard]] std::uint64_t expected_seq() const noexcept {
    return expected_seq_;
  }

 private:
  std::uint64_t expected_seq_{0};
  bool max_consumed_{false};
};

}  // namespace feedhub

