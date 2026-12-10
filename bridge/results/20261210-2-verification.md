# F1.2 联调验证结果

## 环境

- 时间：2026-12-10T12:46:41Z
- 系统：Linux 6.8.0-151-generic x86_64
- 编译器：GCC 13.3.0
- CMake：3.28.3
- 构建类型：Debug

## 测试范围

- `feed_bridge_test`：UDP 字段回放、进程内 5 万帧、回环 TCP 5 万帧。
- `trading_runtime_test`：F1.1 的 100 笔混合指令端到端回归，以及 TCP 桥接
  下单到 FeedHub L2 的运行时接线。
- 5 万帧测试由真实 `MatchCore::OrderBook -> EgressRouter -> FeedBridge ->
  FeedHub L2OrderBook` 组成，TCP 接收块固定为 37 字节，覆盖半包重组。

## 命令

普通构建：

```bash
cmake -S . -B build -G Ninja -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target feed_bridge_test trading_runtime_test -j2
TRADEBRIDGE_F1_2_RESULT_FILE="$PWD/results/20261210-2.json" \
  TRADEBRIDGE_RESULT_SUFFIX=normal ./build/tests/feed_bridge_test
TRADEBRIDGE_RESULT_FILE="$PWD/results/20261210-1.json" \
  ./build/tests/trading_runtime_test
```

ASan/UBSan：

```bash
cmake -S . -B build-asan -G Ninja -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --target feed_bridge_test trading_runtime_test -j2
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
  UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1" \
  TRADEBRIDGE_F1_2_RESULT_FILE="$PWD/results/20261210-2.json" \
  TRADEBRIDGE_RESULT_SUFFIX=asan ./build-asan/tests/feed_bridge_test
```

TSan：

```bash
cmake -S . -B build-tsan -G Ninja -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build build-tsan --target feed_bridge_test trading_runtime_test -j2
TSAN_OPTIONS="halt_on_error=1" \
  TRADEBRIDGE_F1_2_RESULT_FILE="$PWD/results/20261210-2.json" \
  TRADEBRIDGE_RESULT_SUFFIX=tsan \
  setarch x86_64 -R ./build-tsan/tests/feed_bridge_test
```

## 结果

| 模式 | 帧数 | 缺口 | 重复 | 覆盖 | 解码错误 | 发送/接收错误 | 盘口对拍 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 进程内 | 50000 | 0 | 0 | 0 | 0 | 0/0 | 通过 |
| 回环 TCP | 50000 | 0 | 0 | 0 | 0 | 0/0 | 通过 |
| 回环 UDP | 4 | 0 | 0 | 0 | 0 | 0/0 | 字段回放通过 |

- 进程内和 TCP 最后序号均为 50000，TCP 收发字节均为 2000000。
- FeedHub Top-10 买卖档位的价格、总量和订单数与 MatchCore 完全一致。
- 普通、ASan/UBSan、TSan 三套测试均通过，无 sanitizer 告警。
- 普通模式下 F1.1/TCP 运行时回归连续执行 50 次，50/50 通过。

机器可读结果：

- `results/20261210-2-normal.json`
- `results/20261210-2-asan.json`
- `results/20261210-2-tsan.json`
- `results/20261210-1.json`
- `results/20261210-1-asan.json`
- `results/20261210-1-tsan.json`
