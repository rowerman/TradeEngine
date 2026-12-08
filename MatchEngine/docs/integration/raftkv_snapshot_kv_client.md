# RaftKvSnapshotKvClient

## 职责

- 将 RaftKV `raftkv::KVClient` 的异步回调接口适配为同步 `SnapshotKvClient`。
- 为 `KvSnapshotStore` 提供单 Key 读取、顺序写入和完整范围扫描。
- 将 RaftKV 的 `NotFound`、连接错误、超时和重试最终结果映射为快照存储所需的
  成功、未找到或失败状态。

## 依赖关系

- 依赖 `KvSnapshotStore` 定义的 `SnapshotKvClient` 端口。
- 实现依赖 RaftKV 的 `raftkv_client` 静态库。
- 核心 `matchcore::matchcore` 不包含 RaftKV 类型；适配器单独编译为
  `matchcore::raftkv_snapshot`。
- RaftProxy 若直接提供 `SnapshotKvClient` 实现，也可复用同一快照存储，无需修改
  `KvSnapshotStore`。

## 构建与测试

```bash
source /home/devtools/env.sh
cmake --preset raftkv
cmake --build --preset raftkv
ctest --preset raftkv
```

可通过 `-DRAFTKV_SOURCE_DIR=<path>` 指定 RaftKV 源码目录。默认读取
`../../Raft/RaftKV`。

## 使用约束

- 构造前必须完成 `raftkv::KVClient::Create`，并保持 `KVClient` 和其
  `EventLoop` 的生命周期长于适配器。
- `KVClient` 必须已调用 `Start`，且对应 `EventLoop` 应在另一线程运行。
- `Get`、`Apply` 和 `Scan` 会等待异步回调完成，禁止在 `KVClient` 所属
  `EventLoop` 线程调用。
- `Apply` 按传入顺序逐一执行写操作；删除不存在的 Key 视为成功。
- `Scan` 会按半开区间自动续页，直到服务端返回 `has_more = false`。
- 适配器本身不提供并发调用保护；快照存储工作线程应串行调用。

## 修改注意事项

- 每次异步请求被接受后必须保证等待对应回调，不能在回调到达前销毁 promise。
- `Scan` 续页起点必须严格前进，否则返回失败，避免无限循环。
- 不得把 RaftKV 头文件引入核心 `matchcore` 目标。
- 修改错误映射时必须保留 `NotFound` 与普通传输失败的区分。
