#include "feedhub/storage/duckdb_daily_bar_source.h"

#include <cmath>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <duckdb.hpp>

#include "trading_common/fixed_point.h"

namespace feedhub {

namespace {

constexpr const char* kDailyBarQuery = R"SQL(
SELECT stock_code, trade_date, open, high, low, close,
       volume_share, vwap
FROM md.daily_bar
WHERE stock_code = ? AND trade_date BETWEEN ? AND ?
ORDER BY trade_date
)SQL";

[[nodiscard]] duckdb::date_t ToDuckDate(
    const std::chrono::year_month_day& date) {
  return duckdb::Date::FromDate(
      static_cast<std::int32_t>(date.year()),
      static_cast<std::int32_t>(static_cast<unsigned>(date.month())),
      static_cast<std::int32_t>(static_cast<unsigned>(date.day())));
}

[[nodiscard]] std::chrono::year_month_day ToYearMonthDay(
    duckdb::date_t date) {
  std::int32_t year = 0;
  std::int32_t month = 0;
  std::int32_t day = 0;
  duckdb::Date::Convert(date, year, month, day);
  return std::chrono::year{year} /
         static_cast<unsigned>(month) /
         static_cast<unsigned>(day);
}

[[nodiscard]] bool ToVolume(
    double value,
    trading::Qty* volume) noexcept {
  constexpr double kMax =
      static_cast<double>(std::numeric_limits<trading::Qty>::max());
  const double rounded = std::round(value);
  // DuckDB 将整股成交量存为 DOUBLE，允许浮点表示带来的微小尾差。
  if (!std::isfinite(value) || value <= 0.0 || value >= kMax ||
      std::abs(value - rounded) > 1e-6) {
    return false;
  }
  *volume = static_cast<trading::Qty>(rounded);
  return true;
}

}  // namespace

struct DuckDbDailyBarSource::Impl {
  explicit Impl(const std::string& database_path) {
    duckdb::DBConfig config(true);
    database = std::make_unique<duckdb::DuckDB>(
        database_path, &config);
    connection =
        std::make_unique<duckdb::Connection>(*database);
  }

  std::unique_ptr<duckdb::DuckDB> database;
  std::unique_ptr<duckdb::Connection> connection;
  std::mutex mutex;
};

DuckDbDailyBarSource::DuckDbDailyBarSource(
    std::string database_path)
    : impl_(std::make_unique<Impl>(database_path)) {}

DuckDbDailyBarSource::~DuckDbDailyBarSource() = default;

DuckDbDailyBarSource::DuckDbDailyBarSource(
    DuckDbDailyBarSource&&) noexcept = default;

DuckDbDailyBarSource& DuckDbDailyBarSource::operator=(
    DuckDbDailyBarSource&&) noexcept = default;

bool DuckDbDailyBarSource::LoadDailyBars(
    std::string_view stock_code,
    std::chrono::year_month_day start_date,
    std::chrono::year_month_day end_date,
    std::vector<trading::DailyBarRecord>* bars) {
  if (bars == nullptr || stock_code.empty() ||
      !start_date.ok() || !end_date.ok() ||
      start_date > end_date) {
    return false;
  }

  std::lock_guard lock{impl_->mutex};
  try {
    auto statement =
        impl_->connection->Prepare(kDailyBarQuery);
    if (!statement || statement->HasError()) {
      return false;
    }

    duckdb::vector<duckdb::Value> parameters{
        duckdb::Value(std::string(stock_code)),
        duckdb::Value::DATE(ToDuckDate(start_date)),
        duckdb::Value::DATE(ToDuckDate(end_date)),
    };
    auto result = statement->Execute(parameters, false);
    if (!result || result->HasError()) {
      return false;
    }

    std::vector<trading::DailyBarRecord> loaded;
    for (const auto& row : *result) {
      for (duckdb::idx_t column = 0; column < 8; ++column) {
        if (row.IsNull(column)) {
          return false;
        }
      }

      trading::DailyBarRecord record;
      record.stock_code = row.GetValue<std::string>(0);
      record.trade_date =
          ToYearMonthDay(row.GetValue<duckdb::date_t>(1));
      const double open = row.GetValue<double>(2);
      const double high = row.GetValue<double>(3);
      const double low = row.GetValue<double>(4);
      const double close = row.GetValue<double>(5);
      const double volume = row.GetValue<double>(6);
      const double vwap = row.GetValue<double>(7);

      // DuckDB 日线价格以元存储，边界处统一转为四位定点。
      record.open = trading::ToFixedPrice(open);
      record.high = trading::ToFixedPrice(high);
      record.low = trading::ToFixedPrice(low);
      record.close = trading::ToFixedPrice(close);
      record.vwap = trading::ToFixedPrice(vwap);
      if (!ToVolume(volume, &record.volume) ||
          !record.trade_date.ok() ||
          record.trade_date < start_date ||
          record.trade_date > end_date ||
          record.open <= 0 || record.high <= 0 ||
          record.low <= 0 || record.close <= 0 ||
          record.high < std::max(record.open, record.close) ||
          record.low > std::min(record.open, record.close) ||
          record.vwap <= 0 || record.vwap < record.low ||
          record.vwap > record.high ||
          (!loaded.empty() &&
           loaded.back().trade_date >= record.trade_date)) {
        return false;
      }
      loaded.push_back(std::move(record));
    }
    *bars = std::move(loaded);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

}  // namespace feedhub
