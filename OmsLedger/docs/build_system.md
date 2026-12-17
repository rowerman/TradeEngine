# 构建系统

## 负责功能

根 `CMakeLists.txt` 创建 `omsledger::omsledger` 目标，并接入：

- 同级 `trading_common` 的公共交易契约；
- 同级 `event_bus` 的共享内存日志和订阅通道；
- 同级 `RaftProxy` 的 `raftproxy_txn` MVCC 客户端目标；
- 同级 `RaftPD` 的 `raftpd_metadata` 全局号段分配实现；
- 同级 `PretradeRisk` 的账户初始状态契约与测试用 `riskgate` 目标；
- GoogleTest 单元测试；
- 可选的 `risk_awaiter_bench` 协程分配与延迟基准和
  `report_dispatcher_bench` 百万笔回报分发基准；
- 互斥的 ASan/TSan 构建选项。

## 依赖关系

- `TRADING_COMMON_SOURCE_DIR`：默认指向 `../trading_common`。
- `OMSLEDGER_EVENT_BUS_SOURCE_DIR`：默认指向 `../event_bus`。
- `OMSLEDGER_RAFTPROXY_SOURCE_DIR`：默认指向 `../RaftProxy`。
- `OMSLEDGER_RAFTPD_SOURCE_DIR`：默认指向 `../RaftPD`。
- `OMSLEDGER_RAFTKV_SOURCE_DIR`：默认指向 `../RaftKV`。
- `OMSLEDGER_RISKGATE_SOURCE_DIR`：默认指向 `../PretradeRisk`。
- RaftProxy 使用其同级的 `RaftKV` 和 `RaftPD`，首次链接时通过
  ExternalProject 按需构建 RaftKV 静态库。
- RaftPD 的 `raftpd_metadata` 通过独立 ExternalProject 构建，并继承本次
  OmsLedger 构建的 sanitizer 配置。
- RiskGate 由测试目录按需引入并关闭其独立测试树，避免目标名冲突；其
  sanitizer 配置继承 OmsLedger。
- 顶层未预先加入 `event_bus` 时，OmsLedger 以 `EXCLUDE_FROM_ALL` 引入其
  库目标，避免与顶层 `BUILD_EVENT_BUS` 重复定义。

## 构建与测试

```bash
source /home/devtools/env.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target smoke_test
ctest --test-dir build -R SmokeTest --output-on-failure
```

构建协程唤醒桥基准：

```bash
cmake -S . -B build-f23-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DOMSLEDGER_ENABLE_FULL_CLUSTER_TEST=OFF \
  -DOMSLEDGER_BUILD_BENCHMARKS=ON
cmake --build build-f23-bench --target risk_awaiter_bench
./build-f23-bench/risk_awaiter_bench
```

构建百万笔回报分发基准：

```bash
cmake -S . -B build-f24-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DOMSLEDGER_ENABLE_FULL_CLUSTER_TEST=OFF \
  -DOMSLEDGER_BUILD_BENCHMARKS=ON
cmake --build build-f24-bench --target report_dispatcher_bench
./build-f24-bench/report_dispatcher_bench
```

## Sanitizer

ASan 与 TSan 不能同时开启：

```bash
cmake -S . -B build-asan -G Ninja -DOMSLEDGER_ENABLE_ASAN=ON
cmake -S . -B build-tsan -G Ninja -DOMSLEDGER_ENABLE_TSAN=ON
```

## 修改注意事项

- 修改依赖目标名时必须同步检查 `omsledger::omsledger` 的传递依赖。
- RaftProxy、RaftPD 和 RaftKV 路径变化时应通过 CMake 缓存变量覆盖，不修改
  用户环境。
- smoke test 必须实际调用 RaftProxy 客户端代码，不能只验证头文件可包含。
- `risk_awaiter_bench` 通过全局 `operator new` 统计 C++ 堆分配，不能与
  Sanitizer 构建同时使用。
- `report_dispatcher_bench` 默认执行 10 万笔预热和 100 万笔并发生产消费，
  可传入 `events capacity` 调整规模。
