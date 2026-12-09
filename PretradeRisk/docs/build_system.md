# 构建与测试

## 默认构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

默认使用同级 `../trading_common`。目录不同时通过
`-DTRADING_COMMON_SOURCE_DIR=/path/to/trading_common` 指定。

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
