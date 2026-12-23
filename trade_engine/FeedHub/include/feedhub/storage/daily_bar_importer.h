#pragma once

#include <chrono>
#include <cstddef>
#include <string>

#include "feedhub/storage/kv_market_store.h"
#include "trading_common/daily_bar_source.h"

namespace feedhub {

// 指定一个证券代码到内部标的编号的日线导入请求。
struct DailyBarImportRequest {
  std::string stock_code;
  trading::SymbolId symbol_id{0};
  std::chrono::year_month_day start_date{};
  std::chrono::year_month_day end_date{};
};

// 将公共日线记录转换为 UTC 日桶并整批写入行情存储。
class DailyBarImporter {
 public:
  DailyBarImporter(
      trading::IDailyBarSource& source,
      KvMarketStore& store) noexcept;

  DailyBarImporter(const DailyBarImporter&) = delete;
  DailyBarImporter& operator=(const DailyBarImporter&) = delete;
  DailyBarImporter(DailyBarImporter&&) = delete;
  DailyBarImporter& operator=(DailyBarImporter&&) = delete;

  [[nodiscard]] bool ImportToStore(
      const DailyBarImportRequest& request,
      std::size_t* imported_bars = nullptr) const;

 private:
  trading::IDailyBarSource& source_;
  KvMarketStore& store_;
};

}  // namespace feedhub
