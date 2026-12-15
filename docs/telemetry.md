# telemetry

`telemetry` 提供订单全链路低开销时间戳采集，不负责指标聚合、导出或线程调优。

## 职责

- `NowNs()` 通过 `CLOCK_MONOTONIC_RAW` 返回不受时间墙钟调整影响的纳秒值。
- `CalibrateTsc()` 在 x86 环境校准 TSC 到纳秒的换算参数。
- `RecordStage()` 将时间戳写入 `TraceAndOrderMeta` 的入口、风控、撮合或出盘字段。
- `LatencyTracker` 保存一份校准结果，供同一运行链路复用。

## 接口

默认打点直接使用系统单调时钟：

```cpp
telemetry::RecordStage(meta, telemetry::Stage::kRisk);
```

需要确定性测试或显式选择 TSC 时，可先校准并复用一个跟踪器：

```cpp
const auto calibration = telemetry::CalibrateTsc();
telemetry::LatencyTracker tracker{*calibration};
tracker.RecordStage(meta, telemetry::Stage::kMatch);
```

阶段与元数据字段的对应关系固定为：

| `Stage` | `TraceAndOrderMeta` 字段 |
| --- | --- |
| `kIngress` | `ts_ingress_ns` |
| `kRisk` | `ts_risk_ns` |
| `kMatch` | `ts_match_ns` |
| `kEgress` | `ts_egress_ns` |

## 时钟模式

默认路径使用 `CLOCK_MONOTONIC_RAW`。构建时传入
`-DTELEMETRY_ENABLE_RDTSC=ON` 后，默认构造函数和双参数 `RecordStage()` 使用
TSC；校准不可用时仍退回系统单调时钟。

TSC 换算是无除法的 128 位定点乘法。该模式要求运行平台的 TSC 稳定且各 CPU
同步，生产启用时应在启动阶段创建 `LatencyTracker` 完成校准，并结合绑核使用；
否则保持默认系统单调时钟模式。

## 依赖关系

- 依赖 `trading_common::trading_common` 的 `TraceAndOrderMeta` 契约。
- 不被其他业务模块反向依赖，业务模块按阶段调用其公开接口。
- 单元测试使用 GTest；运行库不依赖第三方库，也不分配堆内存或加锁。

## 修改约束

- 打点只写本阶段字段，不得覆盖定序、任期或业务字段。
- 热路径不得加入堆分配、锁、日志输出或系统墙钟调用。
- TSC 参数变化必须同步检查乘除精度、溢出饱和和无效校准回退测试。
- 新增阶段时需同步公共元数据布局和全部调用方，不能直接复用保留字段。
