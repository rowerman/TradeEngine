# F3.1 联调验证结果

## 环境

- 时间：2026-12-10T13:21:30Z
- 系统：Linux x86_64
- 构建类型：Debug
- 普通、ASan/UBSan、TSan

## 测试范围

- `RecoveryOrchestrator` 使用 `std::latch` 同步 RaftPD、KV-store、RaftProxy
  三路探活。
- 号段检查覆盖订单号和成交号分配。
- OMS 真实 `StateExporter` 恢复两个账户及持仓。
- MatchCore 真实 `KvSnapshotStore`/`RecoveryLoader` 恢复活跃订单、WAL 和
  初始 L2。
- 冷启动、快照加 WAL 重启、双标的连续行情序号验证。
- 健康检查、号段、OMS 账本和 MatchCore 快照故障注入验证接单闸门保持关闭。

## 命令

普通：

```bash
cmake --build build -j2
ctest --test-dir build \
  -R 'trading_runtime_test|feed_bridge_test|recovery_orchestrator_test|ashare_replay_driver_test|system_invariant_auditor_test' \
  --output-on-failure
```

ASan/UBSan：

```bash
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
  UBSAN_OPTIONS=halt_on_error=1 \
  TRADEBRIDGE_F3_1_RESULT_FILE="$PWD/results/20261210-5-asan.json" \
  ./build-asan/tests/recovery_orchestrator_test
```

TSan：

```bash
TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1 \
  TRADEBRIDGE_F3_1_RESULT_FILE="$PWD/results/20261210-5-tsan.json" \
  setarch x86_64 -R ./build-tsan/tests/recovery_orchestrator_test
```

## 结果

| 模式 | 恢复测试 | 受影响回归 |
| --- | ---: | --- |
| 普通 | 7/7 通过 | 5/5 通过 |
| ASan/UBSan | 7/7 通过 | 无 sanitizer 告警 |
| TSan | 7/7 通过 | 无数据竞争告警 |

恢复结果：

| 场景 | 下一订单定序号 | 下一行情序号 | 结果 |
| --- | ---: | ---: | --- |
| 冷启动 | 1 | 3 | 通过 |
| 快照 + WAL 重启 | 43 | 82 | 通过 |

快照包含一个买盘和一个卖盘，WAL 重放后恢复两个档位；首个新订单被接收，
实时行情从快照帧之后继续且缺口数为 0。双标的恢复共安装 7 个快照帧，最后
行情序号为 97，下一行情序号为 98。

机器可读结果：

- `results/20261210-5.json`
- `results/20261210-5-asan.json`
- `results/20261210-5-tsan.json`
