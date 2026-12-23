# F2.2 联调验证结果

## 环境

- 时间：2026-12-10T13:10:24Z
- 系统：Linux 6.8.0-151-generic x86_64
- 编译器：GCC 13.3.0
- CMake：3.28.3
- 构建类型：Debug

## 测试范围

- `SystemInvariantAuditor` 一致快照、资金错账、持仓错账、L2 不一致、成交量
  不一致和账户集合不一致六项单元测试。
- 100,000 笔 A 股合成订单经 `TradingRuntime -> RiskGate -> MatchCore ->
  FeedHub`，成交结算进入真实 `SettlementEngine` 和内存事务账本。
- Runtime 停机后采集 RiskGate、FeedHub、MatchCore 和 OMS 四侧终态，执行
  INV-1 至 INV-4。
- `TradingRuntimeTest`、`FeedBridgeTest` 和 `AShareReplayDriverTest` 回归。

## 命令

普通与 ASan：

```bash
cmake --build build --target system_invariant_auditor_test -j2
TRADEBRIDGE_F2_2_RESULT_FILE="$PWD/results/20261210-4.json" \
  ./build/tests/system_invariant_auditor_test

ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
  UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1" \
  TRADEBRIDGE_F2_2_RESULT_FILE="$PWD/results/20261210-4-asan.json" \
  ./build-asan/tests/system_invariant_auditor_test
```

TSan：

```bash
TSAN_OPTIONS="halt_on_error=1" \
  TRADEBRIDGE_F2_2_ORDER_COUNT=2000 \
  TRADEBRIDGE_F2_2_RESULT_FILE="$PWD/results/20261210-4-tsan.json" \
  setarch x86_64 -R ./build-tsan/tests/system_invariant_auditor_test
```

## 结果

| 模式 | 订单数 | 成交数 | 最后行情序号 | INV-1 | INV-2 | INV-3 | INV-4 |
| --- | ---: | ---: | ---: | --- | --- | --- | --- |
| 普通 | 100000 | 50000 | 150000 | 通过 | 通过 | 通过 | 通过 |
| ASan/UBSan | 100000 | 50000 | 150000 | 通过 | 通过 | 通过 | 通过 |
| TSan | 2000 | 1000 | 3000 | 通过 | 通过 | 通过 | 通过 |

10 万笔订单结束后：

- 买卖账户资金与手续费守恒，RiskGate 与 OMS 账本一致。
- 全账户持仓总量等于初始 50,000 股，逐账户持仓一致。
- FeedHub 与 MatchCore 最终盘口均为空且 Top-10 完全一致。
- OMS、FeedHub、MatchCore 成交总量均为 50,000。

普通回归：

- `TradingRuntimeTest`：2/2 通过。
- `FeedBridgeTest`：3/3 通过，包含 5 万帧进程内和 TCP 回放。
- `AShareReplayDriverTest`：6/6 通过，包含真实 DuckDB 日线读取。

ASan/UBSan 与 TSan 均未报告本项目代码告警。TSan 的 2,000 笔压力流用于在
可接受时间内覆盖新增锁和快照路径，100,000 笔完整验收由普通及 ASan/UBSan
执行。

机器可读结果：

- `results/20261210-4.json`
- `results/20261210-4-asan.json`
- `results/20261210-4-tsan.json`
