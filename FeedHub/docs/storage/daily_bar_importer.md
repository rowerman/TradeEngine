# DuckDB A 股日线导入器

## 职责

`DuckDbDailyBarSource` 只读访问本地 DuckDB 的 `md.daily_bar`，
`DailyBarImporter` 把公共日线记录转换为 FeedHub 的 `1d` K 线并写入
`KvMarketStore`。公共数据源端口定义在
`trading_common/daily_bar_source.h`，DuckDB 和 FeedHub 均不属于公共契约依赖。

## 数据口径

- 查询日期为闭区间，结果按交易日升序。
- DuckDB 四价和 `vwap` 以元存储，入口统一转换为四位定点
  `trading::Price`。
- `volume_share` 单位为股；DuckDB 以 `DOUBLE` 存储，整股允许浮点表示尾差。
- 每个交易日映射为 UTC 对齐的 `[00:00, 次日 00:00)` 日桶。
- `turnover = vwap * volume`，保持 `OhlcvBar::Vwap()` 与四位定点价格一致。

## 调用关系

- `trading::IDailyBarSource` 被 `DailyBarImporter` 调用，可替换为内存 Mock。
- `DuckDbDailyBarSource` 实现公共端口，调用 DuckDB C++ API。
- `DailyBarImporter` 调用 `KvMarketStore::WriteBarsBatch`。
- 真实集成测试调用 `KvMarketStore::QueryBars` 回读，并把同一份日线转换为
  日内模拟成交送入 `BarAggregator` 对拍。

## 写入语义

- 请求必须包含非空证券代码、非零 `SymbolId` 和有效的起止日期。
- 数据源结果必须属于请求证券和闭区间；重复日期、非法 OHLCV、非正成交量、
  VWAP 超出 `[low, high]` 或数值溢出均拒绝。
- 导入器先构造并校验完整批次，再一次调用 KV；任何失败都不会写入部分数据。
- 查询区间没有数据时返回成功，导入数量为 0。

## 构建

默认构建不链接 DuckDB。启用时使用公共 SDK：

```bash
cmake -S . -B build/duckdb -G Ninja \
  -DFEEDHUB_WITH_DUCKDB=ON \
  -DFEEDHUB_DUCKDB_ROOT_DIR=/home/devtools/duckdb/1.5.6
cmake --build build/duckdb
ctest --test-dir build/duckdb -R 'DailyBarImporter|AshareVerify'
```

真实集成测试默认读取
`/home/hanwen/quant/data/databases/quant.duckdb`，可通过
`FEEDHUB_ASHARE_DB` 覆盖路径。

## 修改注意

- 不要在其他模块重复定义日线记录；字段或单位变更必须修改
  `trading_common` 公共契约。
- `sys_days` 的计数单位是天，转换纳秒时必须乘 `86'400 * 1e9`。
- 新增复权口径时应扩展公共查询契约或适配器配置，不能静默切换
  `md.daily_bar`。
- 修改日桶边界时同步检查 `BarAggregator::k1d` 和 KV 的秒级时间键。
