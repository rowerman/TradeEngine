# Telemetry integration overhead and scrape jitter report

生成日期：2026-12-23

## 结论摘要

本次在 Release 构建上完成三组真实 `TradingRuntime` 端到端对比，并执行
ASan+UBSan、TSan 和现有 telemetry 性能测试。三组压测各运行 3 轮，每轮预热
10,000 单、测量 100,000 单；900,000 单测量请求全部被接受，577 次并发 HTTP
抓取全部返回有效 `/metrics`。

结果不能概括为“零性能退化”：

- 仅开启 telemetry 时，相对 OFF 基线，吞吐下降 6.31%，P50/P99/P99.9 分别增加
  5.58%、11.20%、17.08%；
- 在开启 telemetry 的基础上并发抓取 `/metrics`，相对 OFF 基线，吞吐下降
  8.02%，P99/P99.9/P99.99 分别增加 14.71%、29.30%、42.07%；
- 全场景最大值都出现约 17–18 ms 的离散停顿，说明 maxima 受主机调度噪声影响
  很大。并发抓取相对“仅开启 telemetry”的 P99.9 和 P99.99 仍分别增加 10.44%
  和 39.29%，不能把全部尾延迟变化都归因于抓取，也不能据此宣称抓取对尾部没有
  影响。

Sanitizer 检查没有发现 telemetry 集成错误：ASan+UBSan 与 TSan 下
`telemetry_unit_tests` 均通过 31/31，`trading_runtime_test` 均通过 6/6。
TSan 在当前内核上需要关闭 ASLR 后才能启动，详见后文。

## 测试环境与方法

- 内核：`Linux 6.8.0-155-generic`，`x86_64`
- CPU：Intel Xeon Gold 6330 CPU @ 2.00 GHz；`nproc=16`，`lscpu` 报告
  4 sockets × 4 cores × 1 thread，共 16 个可用 CPU
- 编译器：GCC 13.3.0
- CMake：3.28.3；Release 构建类型（`-O3 -DNDEBUG`）
- 源码版本：`2b625e6d01a0b3e9149442a122054691f619849e`
- 运行时：`TradingRuntime` 的 `StrongSync`、进程内 Feed、默认 report queue；
  未启用线程绑核、锁页或实时优先级
- 负载：同一账户对交替提交同价、数量为 1 的卖单和买单，价格为 10.00，
  每两单发生一次撮合；请求构造在计时区间外
- 单笔延迟：从调用 `TradingRuntime::Submit` 开始，到对应
  `std::future<OrderPipelineResult>` 完成且确认状态为 `Accepted` 为止，包含
  排队、风控、撮合和 OMS 完成等待
- 吞吐：请求数除以 100,000 个串行请求的累计耗时（秒）。这里测的是单调用方
  `Submit → 完成` 往返速率，不代表批量流水线模式下的最大系统吞吐
- 预热和样本：先在同一运行时中预热 10,000 单，再测量 100,000 单
- 分位算法：排序后的 nearest-rank；报告值均为 3 个独立进程结果的中位数，
  3 组按 OFF、ON、ON+scrape 的轮换顺序运行，以减少时间漂移偏差
- 抓取：telemetry ON 进程内启动 `MetricsHttpServer`，绑定
  `127.0.0.1:0`；独立客户端线程每 10 ms 建立 TCP 连接并发送真实
  `GET /metrics HTTP/1.1`，校验 HTTP 200 和 `tradeengine_` 响应内容

三组分别从独立 Release 构建运行：

```bash
cmake -S /tmp/f42_driver -B /tmp/build-f42-off -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DF42_TELEMETRY=OFF
cmake --build /tmp/build-f42-off --target f42_bench -j 8
/tmp/build-f42-off/f42_bench --orders 100000 --warmup 10000

cmake -S /tmp/f42_driver -B /tmp/build-f42-on -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DF42_TELEMETRY=ON
cmake --build /tmp/build-f42-on --target f42_bench -j 8
/tmp/build-f42-on/f42_bench --orders 100000 --warmup 10000
/tmp/build-f42-on/f42_bench --orders 100000 --warmup 10000 --scrape
```

临时驱动直接链接 `tradebridge_runtime`，ON 构建同时链接
`telemetry::telemetry`。`f42_bench.cc` 和 `/tmp/build-f42-*` 已按交付约束删除。

## 三组性能对比

下表为三轮结果的中位数。延迟单位均为纳秒，百分比为相对 OFF 中位数的变化；
吞吐的负号表示退化。

| 场景 | 吞吐（单/秒） | P50 ns | P90 ns | P99 ns | P99.9 ns | P99.99 ns | Max ns |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| OFF 基线 | 56700.5 | 16567 | 19429 | 23530 | 30358 | 325740 | 17770378 |
| ON，无抓取 | 53124.4 (-6.31%) | 17491 (+5.58%) | 20892 (+7.53%) | 26166 (+11.20%) | 35544 (+17.08%) | 332261 (+2.00%) | 17372132 (-2.24%) |
| ON + 并发抓取 | 52155.3 (-8.02%) | 17825 (+7.59%) | 21228 (+9.26%) | 26991 (+14.71%) | 39254 (+29.30%) | 462791 (+42.07%) | 18254544 (+2.72%) |

三轮原始结果如下；除吞吐外，本表中的时间单位仍为 ns。

| 轮次 | 场景 | 测量总耗时 ns | 吞吐（单/秒） | P50 | P90 | P99 | P99.9 | P99.99 | Max |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | OFF | 1763652945 | 56700.5 | 16536 | 19429 | 24482 | 35188 | 327693 | 17377251 |
| 2 | OFF | 1823974869 | 54825.3 | 17105 | 19776 | 23530 | 29747 | 325740 | 17770378 |
| 3 | OFF | 1758513076 | 56866.2 | 16567 | 19368 | 23511 | 30358 | 312906 | 18457754 |
| 1 | ON | 1882373342 | 53124.4 | 17491 | 20892 | 26166 | 36488 | 332261 | 17948917 |
| 2 | ON | 1904791862 | 52499.2 | 17733 | 20883 | 25668 | 35544 | 320878 | 17027917 |
| 3 | ON | 1879508906 | 53205.4 | 17459 | 20893 | 26408 | 34230 | 334558 | 17372132 |
| 1 | ON + 抓取 | 1897332301 | 52705.6 | 18143 | 21855 | 27518 | 38651 | 331862 | 17268983 |
| 2 | ON + 抓取 | 1943088568 | 51464.5 | 17768 | 21094 | 26991 | 173112 | 502664 | 18254544 |
| 3 | ON + 抓取 | 1917350370 | 52155.3 | 17825 | 21228 | 26678 | 39254 | 462791 | 18319667 |

ON 相对 OFF 的成本在三个中心分位上方向一致，P50/P90/P99 的每次运行都能观察到
增加，说明它不是由单次离群值造成。ON + scrape 相对 ON 无抓取，吞吐下降
1.82%，P50/P90/P99/P99.9/P99.99 分别增加 1.91%、1.61%、3.15%、10.44%、
39.29%。其中 P99.99 的变化同时受第 2 轮 ON + scrape 抓取耗时升至
8.28 ms、以及主机调度停顿影响；三轮样本不足以把该差异定为稳定的抓取成本，
但足以否定“完全无尾延迟影响”的说法。

## `/metrics` 并发抓取与抖动

三轮 ON + scrape 结果：

| 轮次 | 尝试次数 | 成功次数 | 抓取耗时 P50 ns | P99 ns | Max ns | 发起间隔 P50 ns | P99 ns | Max ns |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 190 | 190 | 408051 | 673909 | 765922 | 10000270 | 10021190 | 10060941 |
| 2 | 195 | 195 | 445926 | 1632780 | 8282334 | 9999968 | 10025446 | 10066746 |
| 3 | 192 | 192 | 450546 | 1152752 | 2410473 | 10000057 | 10076421 | 10115330 |

三轮共尝试 577 次，成功 577 次，无连接失败、超时、非 200 或缺失
`tradeengine_` 内容。三轮抓取耗时的跨轮中位数为 P50 445926 ns、P99 1152752 ns、
每轮最大值的跨轮中位数 2410473 ns。抓取线程配置的目标发起周期是
10 ms；实际发起间隔的跨轮中位数为 P50 10000057 ns、P99 10025446 ns、每轮最大值的跨轮中位数
10066746 ns，即 P99 相对 10 ms 增加 25446 ns。

发起间隔包含网络请求耗时和调度等待，不是单纯的定时器误差。抓取期间
`MetricsHttpServer` 的 HTTP 解析、Prometheus 文本构造和 socket 收发位于独立
低优先级线程，但目标机器没有隔离 CPU 或实时内核，业务线程与抓取线程仍会共享
内存和调度资源。因此这里同时保留抓取耗时和发起间隔，避免把服务处理时间混入
“抖动”后只报告一个总耗时。

## 现有 telemetry 性能测试

使用独立 Release 构建运行：

```bash
cmake -S /home/hanwen/C++/TradeEngine -B /tmp/build-f42-perf -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TELEMETRY=ON -DBUILD_TESTING=ON
cmake --build /tmp/build-f42-perf --target telemetry_performance_tests -j 12
/tmp/build-f42-perf/telemetry/tests/telemetry_performance_tests --gtest_color=no
```

结果：

- `LatencyTrackerPerformanceTest.RecordStageStaysBelowTwentyFiveNanoseconds`：
  PASS，19 ms
- `MetricsRegistryPerformanceTest.HotPathRecordsStayBelowTwentyFiveNanoseconds`：
  PASS，16 ms
- `MetricsRegistryPerformanceTest.HttpScrapingKeepsAtomicRecordsBelowTwentyFiveNanoseconds`：
  PASS，118 ms
- 合计 3/3 通过，154 ms，退出码 0

这些测试只验证独立记录的微基准阈值，不包含本报告的完整 `TradingRuntime`
订单路径，因此不能替代上述 ON/OFF 对比。

## Sanitizer 检查

ASan+UBSan 使用同一 telemetry ON 源码，在 Debug 配置下追加
`-fsanitize=address,undefined -fno-omit-frame-pointer -O1`，并构建
`trading_runtime_test`、`telemetry_unit_tests`：

```bash
cmake -S /home/hanwen/C++/TradeEngine -B /tmp/build-f42-asan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DBUILD_TELEMETRY=ON -DBUILD_TESTING=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build /tmp/build-f42-asan --target trading_runtime_test telemetry_unit_tests -j 8
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  /tmp/build-f42-asan/telemetry/tests/telemetry_unit_tests --gtest_brief=1
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  /tmp/build-f42-asan/bridge/tests/trading_runtime_test --gtest_brief=1
```

结果：

- `telemetry_unit_tests`：31/31 通过，退出码 0，无 ASan/UBSan 报告；
- `trading_runtime_test`：6/6 通过，退出码 0，无 ASan/UBSan 报告。测试主动设置
  `realtime_priority=20` 时按代码设计记录 `Operation not permitted` 并降级为
  默认调度，这不是 sanitizer 告警。

TSan 的构建和启动命令如下：

```bash
cmake -S /home/hanwen/C++/TradeEngine -B /tmp/build-f42-tsan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DBUILD_TELEMETRY=ON -DBUILD_TESTING=ON \
  -DCMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE=PRE_TEST \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build /tmp/build-f42-tsan --target trading_runtime_test telemetry_unit_tests -j 8
setarch x86_64 -R /tmp/build-f42-tsan/telemetry/tests/telemetry_unit_tests --gtest_brief=1
setarch x86_64 -R /tmp/build-f42-tsan/bridge/tests/trading_runtime_test --gtest_brief=1
```

直接启动 TSan 二进制时，GTest 发现测试阶段曾报
`ThreadSanitizer: unexpected memory mapping` 并以状态 66 退出。这是当前内核地址
布局与 TSan 运行时的兼容限制；使用 `setarch x86_64 -R` 关闭该进程的 ASLR 后，
两个二进制均可运行。最终结果：

- `telemetry_unit_tests`：31/31 通过，退出码 0，无 TSan 报告；
- `trading_runtime_test`：6/6 通过，退出码 0，无 TSan 报告；同样只出现预期的
  实时优先级降级消息。

## 已知权衡与后续优化建议

1. `TradingRuntime` 的 ON 路径在风控完成、撮合完成和 OMS 阶段进入
   `latency_histograms_mutex_`，并将阶段样本写入共享直方图。
   `RiskTimestampTable::Store/Take/Erase` 也使用单一互斥锁保护
   `unordered_map`。本次没有单独关闭某个锁做归因实验，因此不能把全部 ON
   成本量化到这两个锁；但代码路径和 ON/OFF 的稳定差异表明它们是优先剖析对象。
   后续可按 `req_id` 分片时序表、按业务线程或 CPU 分片直方图，并在停机或独立
   低频线程中汇总。
2. 本次 `/metrics` 导出没有读取 `RiskTimestampTable` 或
   `latency_histograms_mutex_`，所以抓取期间的额外成本不能直接归因于这两个锁。
   `MetricsRegistry` 导出会遍历多个原子计数和延迟滑窗，而业务热路径也在更新
   这些 atomics；共享缓存行与 CAS 竞争仍需用 CPU 性能计数器 profile 才能确认。
3. `nice=19` 只能降低调度优先级，不能隔离 CPU。部署侧应根据业务线程布局为
   metrics 线程留出或绑定独立核；本次保持与本机默认行为一致，没有人为绑核，
   因此结果反映普通运行方式，而不是隔离后的理论上限。
4. Max 和三组 P99.99 受到离散调度停顿显著影响。若把它作为发布门槛，应增加
   轮次、记录 CPU steal/中断计数，并在固定 CPU 隔离和频率策略的机器上复测，
   而不是只提高订单数继续平均掉尾部。

## 验收结论

- 真实 Release 三组对比、并发 HTTP `/metrics` 抓取、三轮原始数据和中位数均已
  留存；所有订单被接受，所有抓取成功。
- `telemetry_performance_tests`：3/3 通过。
- ASan+UBSan：两组目标共 37 个测试全部通过，无 sanitizer 报告。
- TSan：在 `setarch -R` 规避地址布局启动限制后，两组目标共 37 个测试全部通过，
  无 TSan 报告。
- 性能结论：telemetry ON 有可重复的吞吐和中心分位成本；并发抓取相对 OFF 的
  P99.9/P99.99 有可观测尾部变化。由于没有预先约定“显著退化”的阈值，本次不以
  主观措辞掩盖数据，也不把未隔离的主机停顿全部归因于 telemetry。

因此，F4.2 所需的测量和回归报告已完成，sanitizer 与抓取正确性验收通过；
“开启观测后尾延迟无退化”或“性能零回归”不能作为本次实测结论。建议在决定
生产默认开启 telemetry 前，按上述锁分片和 CPU 隔离方向做一轮定向 profile。
