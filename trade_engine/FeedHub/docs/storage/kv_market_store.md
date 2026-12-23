# KvMarketStore

## 职责

`KvMarketStore` 是行情冷路径归档层，将 L2 快照、闭合 K 线和逐笔成交批量写入
有序 KV 键空间，并支持指定标的、周期和时间范围的顺序查询。

每个行情源通过 `md/ckpt/{feed_id}` 保存最后处理序列号和行情时间，供重启和
异常补录判断断点。

## 键空间

| 数据 | Key |
| :--- | :--- |
| L2 快照 | `md/l2/{symbol_id}/{ts_ms:013d}` |
| K 线 | `md/bar/{symbol_id}/{period}/{ts_sec:012d}` |
| 逐笔成交 | `md/tick/{symbol_id}/{ts_ns:019d}_{seq:020d}` |
| 处理断点 | `md/ckpt/{feed_id}` |

- 时间字段使用固定宽度十进制，保证同一前缀下按字典序等于时间顺序。
- Tick 使用 20 位行情序号区分同一纳秒内的多笔成交。
- L2 时间精度为毫秒，同一毫秒内只能保留一个快照。
- L2、K 线和 Tick 时间字段超过对应固定宽度时拒绝写入或查询。

## 值编码

- 所有值带独立四字节 magic，并使用大端整数编码。
- L2 值固定保存完整 Top-10 买卖档位、最后行情序号和时间。
- K 线值保存标的、周期、时间边界、OHLC、成交量、成交额和不完整标记。
- Tick 值保存标的、时间、行情序号、价格、数量和主动方向。
- 断点值保存最后行情序号和行情时间。
- 编码不依赖结构体填充、主机字节序或 C++ ABI。

## 写入与查询

- `WriteL2SnapshotsBatch`、`WriteBarsBatch` 和 `WriteTicksBatch` 在调用 KV
  前完整校验批次，并拒绝同一批次内的重复 Key。
- `MarketKvClient::Apply` 将一次调用视为一个逻辑批次；任一操作失败返回
  `false`。
- 查询区间为半开区间 `[start_ts_ns, end_ts_ns)`，`limit` 必须大于 0。
- 查询会排序 Scan 结果，校验 Key 中的时间/序号与值内字段一致，再按 `limit`
  截断。
- Scan、解析或校验失败时返回 `false`，不修改调用方输出容器。
- 断点序列号或行情时间不得回退。

## 断档账本

- `RegisterGap` 登记尚未补录的闭区间，并自动合并重叠或相邻范围；
- `PendingGaps` 返回指定行情源当前待补录区间；
- `ResolveGap` 按已补录范围裁剪账本，同一断档可以分多次完成；
- 最新 Tick、K 线和 L2 切片仍可直接写入，不会等待断档补录；
- 断档全部完成后由归档线程更新 `md/ckpt/{feed_id}`；
- 账本当前保存在内存中，用于单个归档进程内的前后台协作。

归档线程从 MatchCore WAL 重放订单后，需要把恢复出的 L2 切片、闭合 K 线和
Tick 转换为对应归档记录，再调用现有批量写接口补录。

## 调用关系

- 被行情归档线程调用，输入来自 `L2OrderBook`、`BarAggregator` 和成交流。
- 依赖 `MarketKvClient` 端口；RaftKV、RaftProxy 或其他实现负责提供
  `Get`、`Apply` 和半开区间 `Scan`。
- `FEEDHUB_WITH_KV_STORE=ON` 时提供 `RaftKvMarketKvClient`，直接适配真实
  `raftkv::KVClient`。
- 被后续回测查询、恢复补录和 `DailyBarImporter` 复用；日线导入以 `1d`
  周期键写入。

## RaftKV 适配器

- `RaftKvMarketKvClient` 使用 Promise/Future 将 RaftKV 异步回调转换为同步端口。
- `Get` 使用 ReadIndex 读路径，并区分成功、未找到和错误。
- `Apply` 按输入顺序逐项执行 Put/Delete，任一操作失败立即返回 `false`。
- `Scan` 使用可配置单页大小，通过最后一条 Key 的后继持续扫描，并合并所有分页。
- `FEEDHUB_WITH_KV_STORE` 默认关闭；关闭时不构建或不链接 RaftKV。

## 修改注意

- 修改值格式时必须更新 magic，并保持定长校验和解码失败事务性。
- 新增数据类型时使用独立 Key 前缀，禁止与现有历史 Key 混写。
- 查询必须遍历完整逻辑范围，不能只返回 KV 的第一页。
- `KvMarketStore` 面向串行冷路径，不提供多写者并发协调。
- 断档账本的读写可以与其他归档写入并发，但不能替代行情批次自身的串行协调。
- L2 毫秒 Key 会合并同毫秒快照；若调整精度必须同步键空间设计和历史兼容。
- 直接 RaftKV 客户端没有跨 Key 原子批量写，`Apply` 失败时可能已有前缀写入。
