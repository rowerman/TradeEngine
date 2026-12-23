#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "trading_common/daily_bar_source.h"

namespace feedhub {

// 只读访问本地 DuckDB 中 md.daily_bar 的 A 股日线源。
class DuckDbDailyBarSource final : public trading::IDailyBarSource {
 public:
  explicit DuckDbDailyBarSource(std::string database_path);
  ~DuckDbDailyBarSource() override;

  DuckDbDailyBarSource(const DuckDbDailyBarSource&) = delete;
  DuckDbDailyBarSource& operator=(const DuckDbDailyBarSource&) = delete;
  DuckDbDailyBarSource(DuckDbDailyBarSource&&) noexcept;
  DuckDbDailyBarSource& operator=(DuckDbDailyBarSource&&) noexcept;

  [[nodiscard]] bool LoadDailyBars(
      std::string_view stock_code,
      std::chrono::year_month_day start_date,
      std::chrono::year_month_day end_date,
      std::vector<trading::DailyBarRecord>* bars) override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace feedhub
