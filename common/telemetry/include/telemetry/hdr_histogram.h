#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <vector>

namespace telemetry {

// 对数刻度延迟直方图；构造后桶数组固定，记录路径不分配内存。
class HdrHistogram {
 public:
  static constexpr std::size_t kSubBucketCount = 128;
  static constexpr std::size_t kExactBucketCount = 256;
  static constexpr std::size_t kHighOctaveCount = 56;
  static constexpr std::size_t kBucketCount =
      kExactBucketCount + kHighOctaveCount * kSubBucketCount;

  HdrHistogram();

  // 记录一个纳秒值。
  void RecordValue(std::uint64_t ns) noexcept;

  // 分位点范围为 [0, 100]；空直方图或非法分位点返回 0。
  [[nodiscard]] std::uint64_t ValueAtPercentile(double percentile) const
      noexcept;

  // 将另一个直方图的样本并入当前直方图。
  void Merge(const HdrHistogram& other) noexcept;

  void Reset() noexcept;
  [[nodiscard]] std::uint64_t Count() const noexcept {
    return total_count_;
  }
  [[nodiscard]] std::uint64_t Min() const noexcept {
    return total_count_ == 0 ? 0 : min_;
  }
  [[nodiscard]] std::uint64_t Max() const noexcept {
    return max_;
  }
  [[nodiscard]] std::size_t BucketCount() const noexcept {
    return buckets_.size();
  }

  // 输出单指标 Markdown 表或 CSV，供多份结果横向比较。
  void DumpReport(std::ostream& os) const;
  void DumpCsv(std::ostream& os) const;

 private:
  static std::size_t BucketIndex(std::uint64_t value) noexcept;
  static std::uint64_t BucketRepresentative(std::size_t bucket) noexcept;

  std::vector<std::uint64_t> buckets_;
  std::uint64_t total_count_{0};
  std::uint64_t min_{0};
  std::uint64_t max_{0};
};

}  // namespace telemetry
