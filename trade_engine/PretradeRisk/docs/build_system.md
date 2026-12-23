# 构建与测试

## 默认构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

默认使用同级 `../trading_common`。目录不同时通过
`-DTRADING_COMMON_SOURCE_DIR=/path/to/trading_common` 指定。
MatchCore 队列头文件默认来自同级 `../MatchEngine`，目录不同时通过
`-DMATCHCORE_SOURCE_DIR=/path/to/MatchEngine` 指定。

## Sanitizer

```bash
cmake -S . -B build-asan -DRISKGATE_ENABLE_ASAN=ON
cmake --build build-asan
ctest --test-dir build-asan --output-on-failure
```

```bash
cmake -S . -B build-tsan -DRISKGATE_ENABLE_TSAN=ON
cmake --build build-tsan
ctest --test-dir build-tsan --output-on-failure
```

ASan 与 TSan 开关互斥，只支持 GCC 或 Clang。
当前 x86_64 Linux 环境启用 TSan 时会通过 `setarch x86_64 -R` 启动测试进程，
避免新内核高熵地址布局与 TSan 影子内存冲突。

## 性能基准

```bash
cmake --build build --target pipeline_bench
./build/tests/pipeline_bench
```

`pipeline_bench` 默认执行 5 轮、每轮 10,000,000 次正式测量并输出单次延迟
报告。该目标单独使用 `-O3 -DNDEBUG`，不注册为普通 CTest 用例。完整实验
记录见
[2026-12-09 RiskPipeline 规则派发对比测试](benchmarks/20261209-pipeline-dispatch.md)。

## 当前测试

- `smoke_test`：验证工程和 `trading_common` 公共契约接入。
- `double_buffer_test`：验证配置快照稳定性和 4 读 1 写并发一致性。
- `config_kv_store_test`：验证配置版本、KV 失败、CRC、确定性编码和往返。
- `sliding_window_test`：验证毫秒边界、环形桶复用、时间跳跃和清零。
- `pipeline_test`：验证规则顺序、短路、空流水线和 Concept 约束。
- `price_limit_rule_test`：验证涨跌停边界、tick 对齐、市价单保守价和缺失标的。
- `extended_rules_test`：验证相对昨收价价格笼子、最小样本、撤单比边界、
  窗口恢复、通过路径零写入和静态流水线组合。
- `stp_rule_test`：验证自成交拦截、撤单释放、价位维护和市价单判断。
- `rate_limit_rule_test`：验证新单/撤单频率、撤单比边界和窗口恢复。
- `balance_rule_test`：验证买单资金、市价单涨停价冻结、手续费、持仓和溢出。
- `account_context_test`：验证买方价格改善、撤单解冻、卖方结算、异常回报
  和冷启动快照一致性。
- `risk_shard_test`：验证分片决策、拒绝、未知账户、输入校验和停止排空。
- `risk_gateway_test`：验证账户路由、FIFO、MatchCore 命令投递、冷启动
  批量恢复、整批原子拒绝和 10 万笔并发请求。
- `matchcore_event_adapter_test`：验证 Egress 单边/双边路由、同账户双角色、
  会话计数、阻塞反压和真实分片成交结算。
- `trading_common_unit_tests`：验证费率条款与 `RiskOrderRequest` 公共契约。

## 当前基准

- `pipeline_bench`：对比编译期 `RiskPipeline` 与虚函数规则列表的派发延迟，
  结果见 [RiskPipeline 派发性能基准](rules/pipeline_benchmark.md)。
