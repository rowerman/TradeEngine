# 构建系统与公共契约接入

## 职责

- 提供 `matchcore::matchcore` CMake 目标，作为后续实现模块的统一入口。
- 从同级 `trading_common` 源码目录引入 `trading_common::trading_common`。
- 为工程定义 Debug、ASan、UBSan 和 TSan 的配置、构建及测试预设。
- 提供 Release 类型的 `bench` 预设，按需构建百万级撮合性能基准和 Phase 2
  档位布局、快照分批微基准。
- 提供 `spin_wait_bench`，对比分级退避与绑核纯忙等的尾延迟和上下文切换。
- 提供可选的 RaftPD 成交号段适配器目标及 `raftpd` 预设。
- 编译 Phase 4 的 KV 世代快照存储及对应单元测试。
- 编译异步快照写入与 `RecoveryLoader` 恢复测试。
- 提供可选的 RaftKV 快照客户端适配器及 `raftkv` 预设。
- 通过 `smoke_test` 验证公共事件契约可被正常包含和使用。
- 编译并运行 `TradingSessionFSM` 的时段迁移、报撤单规则和事件广播单测。
- 编译并运行集合竞价定价、统一价撮合及连续竞价衔接单测。
- 编译并运行 Sequencer 时段广播、集合竞价控制路由和 MatchingShard 分阶段挂单/
  撮合单测。

## 目录

- `include/matchcore/`：对外头文件根目录。
- `src/`：实现文件根目录，按 `auction`、`common`、`book`、`engine`、
  `persist`、`session` 分层。
- `tests/`：测试入口；包含公共契约冒烟测试和按模块划分的单元测试。
- `tests/bench/`：独立的性能基准入口，默认不进入常规测试构建。
- `tests/integration/`：跨模块适配器与外部依赖集成测试。
- `CMakeLists.txt`：工程目标及依赖定义。
- `CMakePresets.json`：常规、Sanitizer 与性能基准构建预设。

## 依赖关系

- `matchcore` 被测试及未来的可执行目标链接。
- `matchcore` 公开依赖 `trading_common::trading_common`。
- 构建工程会调用 `add_subdirectory()` 引入 `../trading_common`。

## 使用方式

```bash
source /home/devtools/env.sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

将 `debug` 替换为 `asan`、`ubsan` 或 `tsan` 即可运行对应检查。
当前主机的 TSan 运行时在新内核的高熵地址布局下会启动失败，因此 `tsan`
预设通过 `setarch x86_64 -R` 启动测试进程；新增测试目标无需单独处理。

构建并运行撮合基准：

```bash
cmake --preset bench
cmake --build --preset bench
./build/bench/match_bench
./build/bench/spin_wait_bench
./build/bench/phase2_order_book_bench
```

构建并测试 RaftPD 成交号段适配器：

```bash
cmake --preset raftpd
cmake --build --preset raftpd
ctest --preset raftpd
```

RaftPD 默认从 `../RaftPD` 读取，可通过 `RAFTPD_SOURCE_DIR` 覆盖。
适配器构建使用独立的外部构建目录，不把 RaftPD 类型加入核心 `matchcore`
目标。

构建并测试 RaftKV 快照客户端适配器：

```bash
cmake --preset raftkv
cmake --build --preset raftkv
ctest --preset raftkv
```

RaftKV 默认从 `../RaftKV` 读取，可通过 `RAFTKV_SOURCE_DIR` 覆盖。

## 修改注意事项

- 公共类型和事件结构只能修改 `trading_common`，不得在 `matchcore` 内重复定义。
- `trading_common` 源码位置可通过 `TRADING_COMMON_SOURCE_DIR` 覆盖。
- 新增实现目标应私有链接 `matchcore::matchcore`，并保持 C++20 与 `-Werror` 检查。
- `KvSnapshotStore` 通过 `SnapshotKvClient` 注入 KV 能力，测试使用内存实现。
- `recovery_loader_test` 覆盖快照导出、异步世代切换、WAL 重放，以及 5 万条命令、
  两次快照后执行 `SIGKILL` 的进程恢复。
- 基准目标由 `MATCHCORE_BUILD_BENCHMARKS` 控制，常规测试预设默认关闭。
- RaftPD 适配器由 `MATCHCORE_BUILD_RAFTPD_ADAPTER` 控制，默认关闭。
- RaftKV 快照适配器由 `MATCHCORE_BUILD_RAFTKV_SNAPSHOT` 控制，默认关闭。
