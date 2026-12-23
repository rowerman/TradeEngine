#pragma once

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "trading_common/types.h"

namespace trading {

// A 股日线记录；价格和 VWAP 均使用四位定点比例。
struct DailyBarRecord {
  std::string stock_code;
  std::chrono::year_month_day trade_date{};
  Price open{0};
  Price high{0};
  Price low{0};
  Price close{0};
  Qty volume{0};
  Price vwap{0};
};

// 日线数据源端口；查询日期为闭区间，成功时按要求覆盖输出。
class IDailyBarSource {
 public:
  virtual ~IDailyBarSource() = default;

  virtual bool LoadDailyBars(
      std::string_view stock_code,
      std::chrono::year_month_day start_date,
      std::chrono::year_month_day end_date,
      std::vector<DailyBarRecord>* bars) = 0;
};

}  // namespace trading
