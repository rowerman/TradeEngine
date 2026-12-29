# RaftProxy Phase 4 F4.3 四种开关组合与全 Sanitizer 回归验收报告

本报告对应 `refine/20261225_raftproxy_ext/raftproxy_ext_feature_record.md` 中的 F4.3。验收范围：`(RAFTPROXY_USE_TE_NET, RAFTPROXY_USE_TE_CORO)` 的 4 种组合 × 3 种构建/Sanitizer 模式（共 12 组），另加 `(USE_TE_NET=ON, USE_TE_CORO=ON, ADMIN_HTTP=ON)` 全开关联调的 Debug 与 TSan 2 组，共 **14 组**。

本轮仅修改了 `raft_storage/RaftProxy/CMakeLists.txt` 一处测试注册（详见 §3，为回归中实际发现的 TSan 测试失败所做的最小修复），未修改任何 `RaftKV`、`RaftPD`、`common/**` 或 `raft_storage/RaftProxy` 的 C++ 生产源码，未改动无关未提交文件，未执行 `git commit`。

---

## 1. 测试环境与构建口径

| 项目 | 实测值 |
| :--- | :--- |
| 仓库/基线 | `/home/hanwen/C++/TradeEngine`，`main` 分支，HEAD `40855d2` |
| 主机/OS | `Linux zhanghanwen 6.8.0-155-generic #155-Ubuntu SMP PREEMPT_DYNAMIC Wed Dec 2 12:32:28 UTC 2026 x86_64` |
| CPU | `Intel(R) Xeon(R) Gold 6330 CPU @ 2.00GHz`，16 vCPU |
| 内存 | 15 GiB（可用约 13 GiB），回归使用 `cmake --build ... -j8` |
| 编译器 | `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` |
| 构建工具 | CMake 3.28.3，C++20，`Unix Makefiles`，vcpkg toolchain `/home/devtools/vcpkg/scripts/buildsystems/vcpkg.cmake` |
| 编译选项 | RaftProxy 目标统一 `-Wall -Wextra -Wpedantic` |
| Sanitizer 选项 | `ENABLE_ASAN=ON` → `-fsanitize=address,undefined -fno-omit-frame-pointer`；`ENABLE_TSAN=ON` → `-fsanitize=thread -fno-omit-frame-pointer`（并传播至 `te::net`/`te::coro`/`RaftKV` 外部构建） |
| 测试过滤 | 全部构建均设置 `RAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF`（不运行 `full_cluster_integration`） |

每组统一使用以下 CMake 参数（仅下表中的变量不同）：

```bash
cmake -S raft_storage/RaftProxy -B /tmp/te_f43_<case> \
  -DCMAKE_TOOLCHAIN_FILE=/home/devtools/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_BUILD_TYPE=Debug \
  -DENABLE_ASAN=<OFF|ON> -DENABLE_TSAN=<OFF|ON> \
  -DRAFTPROXY_USE_TE_NET=<OFF|ON> \
  -DRAFTPROXY_USE_TE_CORO=<OFF|ON> \
  -DRAFTPROXY_ENABLE_ADMIN_HTTP=<OFF|ON> \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
CMAKE_BUILD_PARALLEL_LEVEL=8 cmake --build /tmp/te_f43_<case> -j8
ctest --test-dir /tmp/te_f43_<case> --output-on-failure
```

ASan+UBSan 组运行 `ctest` 时额外设置：

```bash
ASAN_OPTIONS=detect_leaks=1:abort_on_error=0 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir /tmp/te_f43_<case> --output-on-failure
```

使任何 UBSan 报告立即以非零码失败、内存泄漏由 LeakSanitizer 在进程退出时判为失败，确保 Sanitizer 告警不会被“通过测试”掩盖。TSan 组对 `CMakeLists.txt` 中配置了 `TSAN_OPTIONS` 的 11 个测试注入了 `${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp`（其余测试未注入）。

---

## 2. 回归矩阵总表

| # | Case | `USE_TE_NET` | `USE_TE_CORO` | `ADMIN_HTTP` | 构建模式 | 构建耗时 | 测试通过/总数 | ctest 耗时 | 编译警告（RaftProxy / deps） | Sanitizer 报告 | 结果 |
| --: | :--- | :---: | :---: | :---: | :--- | --: | :---: | --: | :---: | :---: | :---: |
| 1 | `off_off_debug` | OFF | OFF | OFF | Debug | 54.0 s | 24/24 | 2.26 s | 0 / 0 | 0 | PASS |
| 2 | `off_off_asan` | OFF | OFF | OFF | ASan+UBSan | 85.0 s | 24/24 | 4.02 s | 0 / 0 | 0 | PASS |
| 3 | `off_off_tsan` | OFF | OFF | OFF | TSan | 57.0 s | 24/24 | 5.87 s | 0 / 0 | 0 | PASS |
| 4 | `off_on_debug` | OFF | ON | OFF | Debug | 55.0 s | 25/25 | 2.37 s | 0 / 0 | 0 | PASS |
| 5 | `off_on_asan` | OFF | ON | OFF | ASan+UBSan | 91.0 s | 25/25 | 4.18 s | 0 / 0 | 0 | PASS |
| 6 | `off_on_tsan` | OFF | ON | OFF | TSan | 61.0 s | 25/25 | 6.38 s | 0 / 0 | 0 | PASS |
| 7 | `on_off_debug` | ON | OFF | OFF | Debug | 59.0 s | 26/26 | 4.21 s | 0 / 0 | 0 | PASS |
| 8 | `on_off_asan` | ON | OFF | OFF | ASan+UBSan | 89.0 s | 26/26 | 6.46 s | 0 / 0 | 0 | PASS |
| 9 | `on_off_tsan` | ON | OFF | OFF | TSan | 62.0 s | 26/26 | 9.81 s | 0 / 0 | 0 | PASS |
| 10 | `on_on_debug` | ON | ON | OFF | Debug | 58.0 s | 27/27 | 4.33 s | 0 / 0 | 0 | PASS |
| 11 | `on_on_asan` | ON | ON | OFF | ASan+UBSan | 94.0 s | 27/27 | 6.66 s | 0 / 0 | 0 | PASS |
| 12 | `on_on_tsan` | ON | ON | OFF | TSan | 65.0 s | 27/27 | 10.00 s | 0 / 0 | 0 | PASS |
| 13 | `admin_debug` | ON | ON | ON | Debug | 63.0 s | 30/30 | 4.70 s | 0 / 0 | 0 | PASS |
| 14 | `admin_tsan` | ON | ON | ON | TSan | 68.0 s | 30/30 | 11.41 s | 0 / 0 | 0 | PASS |

说明：

- 14/14 组 configure、build、ctest 全部退出码 0，全部测试通过。
- 编译警告统计口径：匹配 GCC 诊断格式 `file:line[:col]: warning:`，再按路径区分 `raft_storage/RaftProxy` 自身源码与 deps（`_deps/`、`RaftKV`、`common/*` 等）。所有 14 组均为 **0 条 RaftProxy 编译警告、0 条 deps 编译警告**；CMake 警告 0 条。
- 每组构建日志中另有 1 条 `gmake[3]: warning: -j0 forced in submake: resetting jobserver mode.`，这是 `ExternalProject_Add(raftkv_external)` 子 make 进程对 jobserver 的提示信息，不属于编译器告警，未计入上表。
- Sanitizer 报告统计口径：扫描 `ERROR: AddressSanitizer` / `LeakSanitizer`、`WARNING: ThreadSanitizer`、`FATAL: ThreadSanitizer`、`runtime error:`、Sanitizer `SUMMARY:` 等关键字。除 §3 修复前的 TSan 测试启动失败外，最终 14 组均为 0 条 ASan/UBSan/TSan 运行期报告。
- 时间统计：构建耗时为从 `cmake --build` 开始到结束的实际时长；ctest 耗时为 ctest 输出中的 `Total Test time (real)`。

---

## 3. 回归中发现的问题与最小修复

### 3.1 发现的问题

首轮运行 TSan 组时，`off_off_tsan`（24 项）与 `off_on_tsan`（25 项）均出现同一个测试失败（以下片段取自 `off_on_tsan`）：

```text
25/25 Test #25: proxy_config_test ..............***Failed    0.01 sec
FATAL: ThreadSanitizer: unexpected memory mapping 0x60fa8cc60000-0x60fa8cc6b000

96% tests passed, 1 tests failed out of 25
```

原因：宿主机内核 6.8 的高熵 ASLR 下，TSan 运行期偶发因地址映射范围冲突直接终止。工程 `CMakeLists.txt` 已为本次矩阵涉及的其他测试通过 `CROSSCOMPILING_EMULATOR` 注入 `setarch <arch> -R`（关闭进程 ASLR），但 `proxy_config_test` 的注册块遗漏了该属性（注：默认 `OFF` 且未纳入本次矩阵的 `raftproxy_telemetry_test` 同样遗漏了该属性，后续开启 Telemetry 时建议一并补齐）。

这是回归中真实复现的测试失败（并非代码竞态告警），按最小精确修复原则处理。

### 3.2 最小修复

仅修改 `raft_storage/RaftProxy/CMakeLists.txt`，为 `proxy_config_test` 补上与其余测试一致的 TSan launcher 配置：

```diff
 add_executable(proxy_config_test
   tests/unit/proxy_config_test.cc
 )
 target_link_libraries(proxy_config_test PRIVATE
   raftproxy_server
   GTest::gtest_main
 )
+if(RAFTPROXY_TSAN_TEST_LAUNCHER)
+  set_property(TARGET proxy_config_test PROPERTY
+    CROSSCOMPILING_EMULATOR "${RAFTPROXY_TSAN_TEST_LAUNCHER}"
+  )
+endif()
 add_test(NAME proxy_config_test COMMAND proxy_config_test)
 set_tests_properties(proxy_config_test PROPERTIES TIMEOUT 30)
```

修复后重新执行全部 14 组回归，全量通过且零 Sanitizer 报告。除此之外未修改任何生产源码或构建配置。

---

## 4. 各组详细测试列表

所有组合的测试集合在 3 种构建模式（Debug / ASan+UBSan / TSan）下完全一致（已逐组比对）：

- `(OFF, OFF)`：24 项
- `(OFF, ON)`：25 项
- `(ON, OFF)`：26 项
- `(ON, ON)`：27 项
- `(ON, ON, ADMIN_HTTP=ON)`：30 项

### 4.1 基础 24 项（`OFF, OFF`）

1. `proxy_smoke_test`
2. `task_test`
3. `executor_test`
4. `when_all_test`
5. `resp_value_test`
6. `resp_parser_test`
7. `kvql_parser_test`
8. `mvcc_codec_test`
9. `txn_context_test`
10. `txn_coordinator_test`
11. `lock_resolver_test`
12. `rpc_awaiter_test`
13. `pd_client_test`
14. `region_cache_test`
15. `circuit_breaker_test`
16. `kv_backend_client_test`
17. `command_dispatcher_test`
18. `pipeline_dispatcher_test`
19. `scatter_gather_test`
20. `kvql_and_hotspot_test`
21. `rate_limiter_test`
22. `client_session_test`
23. `proxy_server_test`
24. `proxy_config_test`

### 4.2 开关增量测试

| 开关组合 | 新增测试 | 总数 |
| :--- | :--- | --: |
| `USE_TE_CORO=ON`（相对 `OFF,OFF`） | `te_coro_adapter_test` | 25 |
| `USE_TE_NET=ON`（相对 `OFF,OFF`） | `te_net_proxy_server_test`、`te_net_fault_injection_test` | 26 |
| `USE_TE_NET=ON, USE_TE_CORO=ON` | 以上 3 项 | 27 |
| `USE_TE_NET=ON, USE_TE_CORO=ON, ADMIN_HTTP=ON` | 再增加 `admin_http_server_test`、`admin_endpoints_test`、`admin_http_test` | 30 |

`(ON, ON)` Debug 下的关键网络/协程/管理面相关测试耗时：`te_net_proxy_server_test` 1.02 s、`te_net_fault_injection_test` 0.94 s、`kvql_and_hotspot_test` 0.08 s、`proxy_config_test` 0.00 s。`admin_debug` 下 `admin_http_server_test` 0.01 s、`admin_endpoints_test` 0.05 s、`admin_http_test` 0.31 s。

---

## 5. 逐组详细日志

每组完整的 configure / build / ctest 输出保存在 `/tmp/te_f43_logs/<case>.log`，汇总摘要在 `/tmp/te_f43_logs/summary.txt`：

```text
/tmp/te_f43_logs/off_off_debug.log   /tmp/te_f43_logs/off_off_asan.log   /tmp/te_f43_logs/off_off_tsan.log
/tmp/te_f43_logs/off_on_debug.log    /tmp/te_f43_logs/off_on_asan.log    /tmp/te_f43_logs/off_on_tsan.log
/tmp/te_f43_logs/on_off_debug.log    /tmp/te_f43_logs/on_off_asan.log    /tmp/te_f43_logs/on_off_tsan.log
/tmp/te_f43_logs/on_on_debug.log     /tmp/te_f43_logs/on_on_asan.log     /tmp/te_f43_logs/on_on_tsan.log
/tmp/te_f43_logs/admin_debug.log     /tmp/te_f43_logs/admin_tsan.log     /tmp/te_f43_logs/summary.txt
```

各组日志均包含：配置参数头、CMake configure 输出、完整编译输出、`ctest --output-on-failure` 逐项列表与统计。大体积临时构建目录 `/tmp/te_f43_<case>` 已在每组完成后删除，仅保留上述精简日志与回归脚本 `/tmp/te_f43_scripts/run_case.sh`、`/tmp/te_f43_scripts/run_all.sh`。

---

## 6. 复现命令

```bash
cd /home/hanwen/C++/TradeEngine

# 单组示例：(ON, ON) + TSan
cmake -S raft_storage/RaftProxy -B /tmp/te_f43_run \
  -DCMAKE_TOOLCHAIN_FILE=/home/devtools/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_BUILD_TYPE=Debug \
  -DENABLE_ASAN=OFF -DENABLE_TSAN=ON \
  -DRAFTPROXY_USE_TE_NET=ON -DRAFTPROXY_USE_TE_CORO=ON \
  -DRAFTPROXY_ENABLE_ADMIN_HTTP=OFF \
  -DRAFTPROXY_ENABLE_FULL_CLUSTER_TEST=OFF
CMAKE_BUILD_PARALLEL_LEVEL=8 cmake --build /tmp/te_f43_run -j8
ctest --test-dir /tmp/te_f43_run --output-on-failure

# ASan+UBSan 单组示例：将 -DENABLE_ASAN=OFF -DENABLE_TSAN=ON 替换为
#   -DENABLE_ASAN=ON -DENABLE_TSAN=OFF
# 并以如下环境运行 ctest：
# ASAN_OPTIONS=detect_leaks=1:abort_on_error=0 \
# UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
# ctest --test-dir /tmp/te_f43_run --output-on-failure

# 全 14 组矩阵（与本次执行一致，逐组清理构建目录）
/tmp/te_f43_scripts/run_all.sh
```

---

## 7. 结论

- F4.3 的 12 组开关 × 构建/Sanitizer 矩阵全部通过；额外的 `ADMIN_HTTP=ON` 与 `USE_TE_NET=ON, USE_TE_CORO=ON` 混编 Debug/TSan 联调 2 组同样全部通过。
- 全矩阵零编译警告（`-Wall -Wextra -Wpedantic` 下 RaftProxy 与 deps 均为 0）、零 ASan/UBSan/TSan 报告、零测试失败。
- 回归过程中发现并最小修复了 `proxy_config_test` 缺失 TSan `CROSSCOMPILING_EMULATOR` 的测试注册缺陷；修复仅涉及 `raft_storage/RaftProxy/CMakeLists.txt` 的 5 行属性配置。
