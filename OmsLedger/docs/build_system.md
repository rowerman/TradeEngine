# 构建系统

## 负责功能

根 `CMakeLists.txt` 创建 `omsledger::omsledger` 目标，并接入：

- 同级 `trading_common` 的公共交易契约；
- 同级 `Raft/RaftProxy` 的 `raftproxy_txn` MVCC 客户端目标；
- GoogleTest 单元测试；
- 互斥的 ASan/TSan 构建选项。

## 依赖关系

- `TRADING_COMMON_SOURCE_DIR`：默认指向 `../trading_common`。
- `OMSLEDGER_RAFTPROXY_SOURCE_DIR`：默认指向 `../../Raft/RaftProxy`。
- RaftProxy 使用其同级的 `RaftKV` 和 `RaftPD`，首次链接时通过
  ExternalProject 按需构建 RaftKV 静态库。

## 构建与测试

```bash
source /home/devtools/env.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target smoke_test
ctest --test-dir build -R SmokeTest --output-on-failure
```

## Sanitizer

ASan 与 TSan 不能同时开启：

```bash
cmake -S . -B build-asan -G Ninja -DOMSLEDGER_ENABLE_ASAN=ON
cmake -S . -B build-tsan -G Ninja -DOMSLEDGER_ENABLE_TSAN=ON
```

## 修改注意事项

- 修改依赖目标名时必须同步检查 `omsledger::omsledger` 的传递依赖。
- RaftProxy 和 RaftKV 路径变化时应通过 CMake 缓存变量覆盖，不修改用户环境。
- smoke test 必须实际调用 RaftProxy 客户端代码，不能只验证头文件可包含。
