# 构建系统

## 基础要求

- CMake 3.20 或更高版本
- 支持 C++20 的编译器
- Ninja
- GoogleTest，由共享 vcpkg 环境提供
- 同仓库 `../trading_common`
- 同仓库 `../MatchEngine`

登录 shell 会加载共享开发环境；非登录 shell 可先执行
`source /home/devtools/env.sh`。

## 常用命令

```bash
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

`CMakePresets.json` 还提供 `asan`、`ubsan` 和 `tsan` 预设。TSan 测试通过
`setarch x86_64 -R` 关闭进程地址随机化，避免运行时的影子内存映射冲突。

## 外部依赖开关

以下选项默认关闭，默认构建不访问外部数据或客户端仓库：

| 选项 | 作用 | 关联路径 |
| :--- | :--- | :--- |
| `FEEDHUB_WITH_DUCKDB` | 构建 DuckDB 日线适配器和真实数据验证 | `FEEDHUB_DUCKDB_ROOT_DIR`；公共默认路径 `/home/devtools/duckdb/1.5.6` |
| `FEEDHUB_WITH_KV_STORE` | 构建真实 RaftKV 行情客户端与集成测试 | `FEEDHUB_KV_STORE_SOURCE_DIR` |
| `FEEDHUB_WITH_RAFT_PROXY` | 预留 RaftProxy 客户端接入 | `FEEDHUB_RAFT_PROXY_SOURCE_DIR` |
| `FEEDHUB_BUILD_BENCHMARKS` | 构建解码、L2 和 K 线热路径微基准 | 无 |

`KvMarketStore` 通过独立的 `MarketKvClient` 端口访问存储；默认构建只使用该
端口，不链接 RaftKV/RaftProxy 网络客户端。启用 `FEEDHUB_WITH_KV_STORE` 后，
会构建 `feedhub::raftkv_market_client` 以及真实 RaftKV 集成测试。

启用 `FEEDHUB_WITH_DUCKDB` 后构建
`feedhub::duckdb_daily_bar_source`，并增加真实 A 股日线导入和
`BarAggregator` 对拍测试。`FEEDHUB_DUCKDB_INCLUDE_DIR` 和
`FEEDHUB_DUCKDB_LIBRARY` 可由 CMake 参数显式覆盖。

## 测试范围

`smoke_test` 验证工程元数据、C++20 标准、`std::ranges` 和 `std::span` 可用；
`common_double_buffer_test` 验证旧快照读者隔离、写者等待和并发读写完整性；
`matchcore_feed_sink_test` 验证 MatchCore 行情入口的字段保持、顺序、反压和
关闭行为；`protocol_decoder_test` 验证大端转换、完整帧、半包、随机切分和
非法 magic；`protocol_gap_detector_test` 验证连续、重复、跳号和最大值序列。
`bus_broadcast_ring_buffer_test` 验证多游标、覆盖恢复和 500 万条并发广播。
`book_l2_order_book_test` 验证 MatchCore 对拍、Top-10、指标、切片和并发查询。
`aggregator_bar_aggregator_test` 验证多周期边界、OHLCV/VWAP、多观察者、
过滤、不完整标记和溢出事务性。
`storage_kv_market_store_test` 验证万级批量写入、时间区间 Scan、Tick 排序、
断点单调性和损坏载荷失败语义。
`storage_daily_bar_importer_test` 验证公共日线契约、UTC 日桶、四位定点、
排序、重复日期和批量写入失败语义。
`recovery_recovery_manager_test` 验证 MatchCore 快照/WAL 兼容解析、闭区间、
稀疏序列号、异步排队和失败事务性。
`integration_consumer_recovery_test` 使用真实广播环、GapDetector、MatchCore
快照/WAL 重放，验证 L2、K 线和归档的异常追平结果。
启用 `FEEDHUB_WITH_KV_STORE` 时，`integration_raftkv_market_store_test` 会
启动真实单节点 RaftKV，经 TCP 验证写入、分页 Scan 和服务重启持久化。
启用 `FEEDHUB_WITH_DUCKDB` 时，`integration_ashare_verify_test` 从本地
`quant.duckdb` 读取真实日线，验证 KV 回读和日线聚合对拍。
后续每次修改只运行受影响模块的单元测试及对应 Sanitizer 测试。

## 热路径基准

```bash
cmake -S FeedHub -B FeedHub/build-f25-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DFEEDHUB_BUILD_BENCHMARKS=ON
cmake --build FeedHub/build-f25-bench --target feedhub_phase2_bench
./FeedHub/build-f25-bench/feedhub_phase2_bench
```

基准测量 16,777,216 帧批量解码、1,000,000 次非 Top-10 档位更新和
100,000 笔 K 线聚合，同时统计 `OnTrade` 热路径的 C++ 堆分配次数。

