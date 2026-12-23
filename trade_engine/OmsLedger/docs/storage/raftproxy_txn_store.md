# RaftProxy 事务账本存储

## 负责功能

`raftproxy_txn_store.h` 定义事务内前缀扫描结果。RaftProxy 事务实现通过
`ScanPrefix()` 提供与事务 `start_ts` 一致的用户 Key 快照：

- 扫描 `W_` Write 索引，保留不晚于 `start_ts` 的每个用户 Key 最新提交版本；
- 对候选 Key 复用事务快照读，排除最新提交为删除的记录；
- 按用户 Key 字典序返回当前可见的 Key/Value。

## 调用关系

- 被哪些模块调用：`StateExporter` 扫描 `oms/acct/` 和 `oms/ord/`。
- 调用了哪些模块：RaftProxy `KvBackendClient` 的物理前缀扫描和
  `TxnContext` 的快照读取。
- 所属接口：`LedgerTransaction` 继承扫描能力，事务工厂创建真实
  RaftProxy 实现。

## 修改注意事项

- 一次导出中的多个前缀扫描必须使用同一个事务 `start_ts`。
- 扫描 Write 索引时只接受合法的 `W_` 用户 Key 记录；损坏记录必须中止
  导出，不能静默漏掉账户或订单。
- 最新提交为 Delete 的 Key 不返回，避免把已删除状态导出给账本。
- 前缀扫描用于启动恢复等低频控制面；不能直接放入订单热路径。
- 事务内本地写缓冲不属于已提交快照，当前扫描只返回可见的已提交数据。
