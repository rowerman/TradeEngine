# TradeEngine 顶层构建

根目录 `CMakeLists.txt` 通过 `bridge` 组装交易核心及完整服务目标，
统一使用 C++20 和 Ninja 预设构建。

## 配置与构建

```bash
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

对应提供 `asan` 和 `tsan` 预设：

```bash
cmake --preset asan
cmake --build --preset asan
ctest --preset asan
```

## 可选模块

以下 CMake 开关默认关闭：

- `BUILD_TELEMETRY`：启用 `telemetry`；
- `BUILD_EVENT_BUS`：启用 `event_bus`；
- `BUILD_GATEWAY`：启用 `gateway`。

`telemetry` 和 `event_bus` 已可通过顶层开关构建。F4.3 起 OmsLedger
直接依赖 `event_bus` 库，因此即使顶层 `BUILD_EVENT_BUS=OFF`，核心运行时仍会
以 `EXCLUDE_FROM_ALL` 引入该库；设为 `ON` 时才把事件总线自身测试纳入顶层
测试集。

### Telemetry

开启遥测模块：

```bash
cmake -S . -B build -G Ninja -DBUILD_TELEMETRY=ON
cmake --build build --target \
  telemetry_unit_tests telemetry_performance_tests telemetry_latency_baseline
ctest --test-dir build --output-on-failure \
  -R '^(ClockTest|HdrHistogramTest|LatencyHistogramSetTest|LatencyTrackerTest|LatencyTrackerPerformanceTest)'
```

默认使用 `CLOCK_MONOTONIC_RAW`。平台具备稳定、同步的 x86 TSC 时，可额外传入
`-DTELEMETRY_ENABLE_RDTSC=ON`，把默认时间戳来源切换为校准后的 TSC。

F1.3 性能基线：

```bash
./bridge/scripts/run_latency_baseline.sh
```

脚本自动完成 Release 构建并运行 50 万笔 MatchCore Default/Tuned 对比，报告
写入 `bridge/results/phase1-latency-baseline.{md,csv}`。

### Event Bus

当前已接入 F4.1 的 `ShmJournal`、F4.2 的 `ShmPublisher` /
`ShmSubscriber`、F4.3 的 Working 订单 Fast-Journal 异步落盘，以及 F4.4 的
确定性日志回放与影子比对：

```bash
cmake -S event_bus -B event_bus/build -G Ninja -DBUILD_TESTING=ON
cmake --build event_bus/build
ctest --test-dir event_bus/build --output-on-failure
```

回放命令构建为 `event_bus_replayer`，用法见
[deterministic_replayer.md](../event_bus/docs/deterministic_replayer.md)。

模块说明见 `event_bus/docs/shm_journal.md` 和
`event_bus/docs/shm_channel.md`。

### Gateway

当前 Gateway 模块接入 F5.1 的报盘与行情定长线协议、F5.2 的 `epoll` 异步
报盘网关和会话状态机、F5.3 的会话令牌桶与 Drop Copy 旁路抄送，以及 F5.4
的 UDP 组播与 TCP 快照/补包行情网关：

```bash
cmake -S gateway -B gateway/build -G Ninja -DBUILD_TESTING=ON
cmake --build gateway/build
ctest --test-dir gateway/build --output-on-failure
```

协议字段、帧头、CRC32 和粘包/半包处理见
[wire_codec.md](../gateway/docs/protocol/wire_codec.md)。会话序号、重连重传、
回报注入和 SHM 接线见
[order_gateway.md](../gateway/docs/order/order_gateway.md)。会话限流和
Drop Copy 接线见
[rate_limit_and_drop_copy.md](../gateway/docs/order/rate_limit_and_drop_copy.md)。
行情增量、快照水位和 TCP 补包格式见
[market_data_gateway.md](../gateway/docs/market/market_data_gateway.md)。
顶层可通过 `-DBUILD_GATEWAY=ON` 一并构建。

## 修改注意

- 顶层开关名称属于构建契约，后续模块接入时不得改名。
- 可选模块若被 `bridge` 依赖，必须在 `bridge` 之前加入顶层构建，避免重复
  定义目标。
- 预设测试只订阅 TradeBridge 测试，避免把依赖模块中未构建的
  `EXCLUDE_FROM_ALL` 测试纳入顶层测试结果。
- TSan 测试预设排除真实 DuckDB 日线回放用例；预编译 `libduckdb.so` 未做
  TSan 插桩，会报告第三方引用计数竞争。应用仍会在 TSan 下编译，其他
  TradeBridge 链路测试继续运行。
