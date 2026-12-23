# F2.1 联调验证结果

## 环境

- 时间：2026-12-10T12:55:05Z
- 系统：Linux 6.8.0-151-generic x86_64
- 编译器：GCC 13.3.0
- CMake：3.28.3
- 构建类型：Debug
- DuckDB：`/home/devtools/duckdb/1.5.6`
- 行情数据库：`/home/hanwen/quant/data/databases/quant.duckdb`

## 测试范围

- 内存日线源：10%/20% 涨跌停生成、查询日期和昨收依赖校验。
- 真实 DuckDB：读取 `md.daily_bar` 中 `SH600000` 的 2026-09-21 至
  2026-09-30 日线，取 2026-09-30 为回放日。
- 混合订单：限价、市价、IOC、FOK、撤单、自成交、超涨停和余额不足。
- 既有 `TradingRuntimeTest`：100 笔混合指令及 TCP 行情桥接回归。

## 命令

普通构建：

```bash
cmake -S . -B build -G Ninja -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target ashare_replay_driver_test -j2
TRADEBRIDGE_F2_1_RESULT_FILE="$PWD/results/20261210-3.json" \
  ./build/tests/ashare_replay_driver_test
TRADEBRIDGE_RESULT_FILE=/tmp/tradebridge-f2-1-runtime.json \
  ./build/tests/trading_runtime_test
```

ASan/UBSan：

```bash
cmake -S . -B build-asan -G Ninja -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --target ashare_replay_driver_test -j2
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
  UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1" \
  TRADEBRIDGE_F2_1_RESULT_FILE="$PWD/results/20261210-3-asan.json" \
  ./build-asan/tests/ashare_replay_driver_test
```

TSan：

```bash
cmake -S . -B build-tsan -G Ninja -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build build-tsan --target ashare_replay_driver_test -j2
TSAN_OPTIONS="halt_on_error=1" \
  TRADEBRIDGE_F2_1_RESULT_FILE="$PWD/results/20261210-3-tsan.json" \
  setarch x86_64 -R ./build-tsan/tests/ashare_replay_driver_test \
  --gtest_filter=-AShareReplayDriverTest.LoadsRealDuckDbDailyBars
```

## 结果

| 模式 | 测试数 | 订单数 | 正常接收 | 异常拒绝 | 非预期结果 | 结论 |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| 普通 | 6 | 11 | 8 | 3 | 0 | 通过 |
| ASan/UBSan | 6 | 11 | 8 | 3 | 0 | 通过 |
| TSan | 5 | 11 | 8 | 3 | 0 | 通过 |

异常订单的实际拒绝原因：

| 场景 | RejectReason |
| --- | --- |
| 同账户交叉买单 | `kSelfTrade` |
| 高于涨停价买单 | `kPriceOutsideLimit` |
| 零资金账户买单 | `kInsufficientFunds` |

真实 DuckDB 日线读取成功，风险配置以上一交易日收盘价为基准生成。普通和
ASan/UBSan 执行全部 6 项测试；TSan 排除真实 DuckDB 用例，只验证驱动、RiskGate
和 Runtime 链路。原因是预编译的 `libduckdb.so` 未做 TSan 插桩，查询内部会报
第三方引用计数竞争。TSan 范围内无本模块或 Runtime 告警，既有 Runtime 两项回归通过。

机器可读结果：

- `results/20261210-3.json`
- `results/20261210-3-asan.json`
- `results/20261210-3-tsan.json`
