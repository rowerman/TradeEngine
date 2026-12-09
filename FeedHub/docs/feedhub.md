# FeedHub 根模块

## 职责

`feedhub::feedhub` 是当前工程的静态库目标，向后续协议、总线、盘口、聚合、
存储和恢复模块提供统一的 C++20 标准、公共头文件路径及基础依赖。

当前包含工程名称/版本常量、MatchCore Egress 行情入口适配器、定长行情批解码、
序列号缺口检测、无锁广播环形队列、L2 盘口镜像和多周期 OHLCV 聚合器。
行情归档通过 `KvMarketStore` 写入 L2、K 线和逐笔成交时序键空间；核心库
包含不依赖 DuckDB 的 `DailyBarImporter`，并提供异步 `RecoveryManager`
只读加载 MatchCore 快照和 WAL。L2、K 线聚合和行情归档均提供恢复状态，
可在跳号或广播覆写后使用补算数据完成原子追平。

## 调用关系

- 被 `tests/smoke_test.cc` 和 `tests/integration/` 下的测试直接链接。
- 被后续所有 FeedHub 子模块链接。
- 调用 `matchcore::matchcore`，间接使用 `trading_common`。
- 行情存储通过 `MarketKvClient` 端口访问 KV，默认构建不链接外部网络客户端。
- 启用 `FEEDHUB_WITH_KV_STORE` 后增加真实 RaftKV 行情客户端目标。
- 启用 `FEEDHUB_WITH_DUCKDB` 后增加隔离的 DuckDB 日线源目标。
- `RecoveryManager` 通过 `MarketKvClient` 读取 MatchCore 快照和 WAL。
- 当前不调用 RaftProxy。

## 修改注意

- 保持 `feedhub::feedhub` 别名不变，新增业务源文件直接加入静态库目标。
- 编译告警通过 `feedhub_build_options` 私有绑定到业务库，测试目标也直接
  链接该选项目标。
- 外部依赖默认关闭，任何可选依赖都必须通过独立目标隔离，不能污染核心目标。
- 引入 MatchCore 时关闭其测试子目录，避免 FeedHub 构建重复运行上游测试。
