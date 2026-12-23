# KvSnapshotStore

## 职责

- 按 `snap_id` 世代保存单标的活跃挂单、盘口元信息和增量 WAL。
- 新世代订单全部写完后才更新 `mc/snap/{symbol_id}/meta`。
- 加载最新世代订单，并读取 `last_seq_num` 之后的 WAL。
- 只清理早于当前 `latest_snap_id` 的旧世代，避免当前快照被误删。

## 依赖关系

- 依赖 `trading_common` 的标的、价格、数量和序号类型。
- 通过 `SnapshotKvClient` 使用 KV 单 Key 读取、批量写和范围扫描能力。
- 当前由 `RaftKvSnapshotKvClient` 适配 RaftKV `KVClient`；核心目标不直接包含
  外部 KV 类型，RaftProxy 也可实现同一端口接入。
- 被后续 `SnapshotThread` 和 `RecoveryLoader` 调用。

## 键空间与编码

| 数据 | Key |
| :--- | :--- |
| 元信息 | `mc/snap/{symbol_id}/meta` |
| 活跃订单 | `mc/snap/{symbol_id}/{snap_id:012d}/ord/{seq_num:020d}` |
| 增量 WAL | `mc/wal/{symbol_id}/{seq_num:020d}` |

- 元信息使用带版本标识的定长二进制格式，保存最新世代、最后定序号、最后行情序号
  和最佳买卖价。
- 订单值使用版本化定长二进制格式，保存定序号、订单号、账户、价格、剩余数量和方向。
- WAL 值是完整的 56 字节 `trading::OrderCommand` 载荷。
- `snap_id` 最大为 12 位十进制数；订单和 WAL 的 `seq_num` 固定为 20 位十进制数。

## 保存与清理顺序

1. 校验新世代必须是当前世代加一，定序号和行情序号不得回退。
2. 清除目标 `snap_id` 前缀下可能由失败重试留下的残留订单。
3. 分批写入全部新订单。
4. 所有订单写成功后，最后写入 `meta`，完成原子可见的世代切换。
5. 调用方在切换成功后调用 `CleanupOldSnapshot` 删除旧世代订单。

- 任一步失败时不得写新 `meta`，旧快照继续有效。
- `CleanupOldSnapshot` 会重新读取 `meta`；`old_snap_id` 大于或等于当前世代时拒绝删除。

## 加载规则

- `meta` 不存在表示首次启动，返回空元信息、空订单和空 WAL。
- 只扫描 `meta.latest_snap_id` 对应的订单前缀，不合并历史世代。
- 订单 Key 后缀必须和值内定序号一致，订单号和定序号不得重复。
- `meta` 中的最佳买卖价必须与订单集合一致。
- WAL 从 `last_seq_num + 1` 开始读取，只接受长度和 `symbol_id` 正确的
  `trading::OrderCommand`。
- 任一解析或 KV 操作失败时返回 `false`，并保持所有输出参数不变。

## 修改注意事项

- `SnapshotKvClient::Apply` 必须把传入批次视为一次逻辑调用；实现可拆成多次写，
  但任一步失败必须返回 `false`。
- `SnapshotKvClient::Scan` 必须遍历完整半开区间 `[start_key, end_key)`，不能只返回
  第一页。
- 不得在订单写完前更新 `meta`，也不得先删除当前世代。
- 修改编码时必须同步版本标识、定长断言和恢复加载校验。
- 该后端用于冷路径，不承诺并发调用安全；快照和恢复线程应各自串行访问。
