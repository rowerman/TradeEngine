# F1.1 联调验证结果

## 结果文件

- `20261210-1.json`：普通构建的 100 笔逐指令结果及汇总指标。
- `20261210-1-asan.json`：AddressSanitizer 构建的相同联调结果。
- `20261210-1-tsan.json`：ThreadSanitizer 构建的相同联调结果。

## 汇总指标

| 指标 | 结果 |
| --- | ---: |
| 提交指令 | 100 |
| OMS 接收 | 100 |
| Working 落盘提交 | 70 |
| OMS 回报事务 | 110 |
| 成交清算事务 | 10 |
| 风控决策/完成 | 100/100 |
| OMS 回报读取 | 120 |
| OMS 回报派发失败 | 0 |
| FeedHub 行情帧 | 100 |
| FeedHub 成交帧 | 10 |
| FeedHub 序号缺口 | 0 |
| FeedHub 覆盖丢帧 | 0 |
| 最后行情序号 | 100 |
| 最终买一 | 107000 x 10 |
| 最终卖一 | 空 |

## 验证命令

普通构建：

```bash
cmake -S . -B /tmp/tradebridge_build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build /tmp/tradebridge_build \
  --target trading_runtime_test --parallel
ctest --test-dir /tmp/tradebridge_build \
  -R trading_runtime_test --output-on-failure
```

结果：1/1 测试通过。

AddressSanitizer：

```bash
cmake -S . -B /tmp/tradebridge_build_asan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address"
cmake --build /tmp/tradebridge_build_asan \
  --target trading_runtime_test --parallel
ctest --test-dir /tmp/tradebridge_build_asan \
  -R trading_runtime_test --output-on-failure
env TRADEBRIDGE_RESULT_FILE="$PWD/AiRecord/results/20261210-1-asan.json" \
  /tmp/tradebridge_build_asan/tests/trading_runtime_test \
  --gtest_filter=TradingRuntimeTest.*
```

结果：1/1 测试通过，无 ASan 告警。

ThreadSanitizer：

```bash
cmake -S . -B /tmp/tradebridge_build_tsan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build /tmp/tradebridge_build_tsan \
  --target trading_runtime_test --parallel
setarch x86_64 -R env \
  TRADEBRIDGE_RESULT_FILE="$PWD/AiRecord/results/20261210-1-tsan.json" \
  /tmp/tradebridge_build_tsan/tests/trading_runtime_test \
  --gtest_filter=TradingRuntimeTest.*
```

结果：1/1 测试通过，无 TSan 告警。直接启动 TSan 二进制时，本机高熵 ASLR
会触发影子内存映射冲突，因此验证命令使用 `setarch x86_64 -R`。
