# RecoveryManager

## 职责

`RecoveryManager` 在 FeedHub 侧只读加载 MatchCore 已持久化的盘口快照与 WAL，
为后续 L2 盘口、K 线聚合和行情归档的异常追平提供异步数据来源。

它不参与撮合热路径，不修改 MatchCore 状态，也不直接重放或应用恢复结果。

## 接口

- `RequestBookRecovery(symbol_id, resume_seq)` 返回
  `std::future<BookRecoveryResult>`，包含最新快照元信息、活跃挂单和
  `snapshot.last_seq_num < seq_num <= resume_seq` 的 WAL。
- `RequestWalRange(symbol_id, start_seq, end_seq)` 返回
  `std::future<WalRangeResult>`，查询闭区间 `[start_seq, end_seq]` 内该标的的
  定序命令。
- `RecoveryStatus::kOk` 表示查询成功；`kNotFound` 表示尚无 MatchCore 快照；
  `kInvalidRequest` 表示标的或序列号参数非法；`kError` 表示 KV、解析或校验失败。

请求提交后立即返回 future。内部单后台线程按提交顺序执行查询，调用方可以并发提交，
但底层同步 KV 客户端不会被多个恢复任务同时访问。

## MatchCore 键空间

| 数据 | Key |
| :--- | :--- |
| 最新快照元信息 | `mc/snap/{symbol_id}/meta` |
| 当前世代活跃挂单 | `mc/snap/{symbol_id}/{snap_id:012d}/ord/{seq_num:020d}` |
| 定序 WAL | `mc/wal/{symbol_id}/{seq_num:020d}` |

- `meta` 保存最新世代号、最后定序号、最后行情序号和最佳买卖价。
- 活跃挂单和 WAL 载荷沿用 MatchCore 的版本化定长编码。
- WAL Key 使用 20 位十进制序列号，遍历顺序等于命令顺序。
- 全局定序号允许因其他标的命令而形成空洞，恢复查询不要求同标的序列连续。

## 查询规则

- 盘口恢复通过 MatchCore `KvSnapshotStore` 的只读加载逻辑解析 `meta` 和当前世代
  订单，确保编码和一致性校验与撮合侧一致。
- 盘口恢复把 WAL 的扫描上界限制到 `resume_seq`，不会读取更晚的无关命令。
- 如果最新快照位点已经晚于 `resume_seq`，返回该快照和空 WAL；调用方应使用快照
  位点丢弃已被快照包含的暂存增量。
- WAL 区间查询对闭区间上界使用后继 Key 作为半开扫描终点。
- Scan 结果会重新排序，并校验 Key、序列号范围、重复项、载荷长度和
  `OrderCommand::symbol_id`。
- 任一失败返回 `kError`，结果中不保留已解析的部分数据。

## 调用关系

- 依赖 `MarketKvClient` 提供同步 `Get` 和完整范围 `Scan`。
- 启用 `FEEDHUB_WITH_KV_STORE` 时由 `RaftKvMarketKvClient` 接入真实 RaftKV。
- 依赖 MatchCore 公开的 `KvSnapshotStore` 和快照数据结构，不修改 MatchCore。
- 被 `L2OrderBook`、`BarAggregator` 和 `KvMarketStore` 的追平流程调用。
- WAL 返回订单命令；L2 增量和成交需由调用侧通过 MatchCore 订单簿重放得到。

## 修改注意

- KV 客户端必须比 `RecoveryManager` 存活更久。
- 不得在后台任务中执行写操作；本模块只负责只读补偿。
- 修改 MatchCore 快照或 WAL Key/编码时，必须同步更新本模块及兼容校验。
- WAL 的闭区间查询必须包含 `end_seq`，不能把上限直接当作半开终点。
- 不要在多个线程中绕过本模块直接复用同一非线程安全 KV 端口。
