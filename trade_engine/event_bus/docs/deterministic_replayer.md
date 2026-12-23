# DeterministicReplayer

## 职责

`DeterministicReplayer` 只读打开历史 `ShmJournal`，按记录中的 `seq_no`
驱动撮合引擎，并生成输入、输出和最终盘口快照的语义摘要。影子模式同时运行
两个独立引擎，逐条指令比较全部 `MatchEvent` 与 L2 增量字段，最后比较完整
L2 盘口快照。

## 被调用关系

- 离线命令 `event_bus_replayer` 打开日志并创建两个独立
  `matchcore::OrderBook` 实例执行影子回放。
- 确定性回放测试直接调用 `Replay()` 和 `ReplayShadow()`。
- 回放核心依赖 `ShmJournal` / `ShmSubscriber`、`trading_common` 事件契约；
  不依赖具体撮合实现。`BookReplayEngine<Book>` 负责把同一份日志适配到真实
  撮合订单簿。

## 输入日志

日志负载固定为 `SequencedOrderCommand`：

- `command`：完整的 `trading::OrderCommand`，包含新单或撤单；
- `seq_num`：全局撮合定序号，按日志顺序必须严格连续递增；
- 结构大小为 192 字节、64 字节对齐，满足 `ShmPublisher` /
  `ShmSubscriber` 的固定布局要求。

该格式用于 `ord_in` 指令日志，与 F4.3 的 `WorkingOrderCommit` 异步落盘日志
相互独立。回放器不读取或修改业务账本。

## 读取与状态校验

- 以 `OpenReadOnly()` 打开日志，根据容量计算当前仍保留的最旧槽位；不调用
  `RecoverWriteSequence()`，不修改共享内存控制头。
- `expected_first_sequence` 非零时，实际首号晚于期望值返回 `kOverrun`，早于
  期望值返回 `kFirstSequenceMismatch`。
- 后续记录必须等于前一条 `seq_no + 1`；重复或倒退返回
  `kSequenceOutOfOrder`，跳号返回 `kSequenceGap`。
- `validate_storage_sequence` 打开后，额外要求业务 `seq_no` 与 SHM 槽位序号
  一致。
- `max_records` 只限制本次处理条数；仍有未读记录时 `truncated=true`，已处理
  部分是确定性的前缀。

## 输出比较与摘要

- `ReplayOutput` 是有序的 `MatchEvent` / `L2LevelDelta` 联合体，保留同一指令
  产生的 Ack、Trade、Canceled、Rejected 和盘口变化的原始顺序。
- 影子比对先检查输出条数和 variant 类型，再逐字段比较事件内容；哈希只用于
  留档和快速核对，不替代字段比较。
- 每条指令比较成功后，把指令序号、输出数量和全部输出字段折叠进
  `output_hash`；输入命令字段折叠进 `input_hash`。
- 回放结束后，引擎导出全部标的、买卖两侧的完整 L2 档位。影子模式比较档位
  数量、方向、价格、总量和订单数，并输出主引擎的 `snapshot_hash`。
- 逐笔差异会返回首个差异指令的 `mismatch_sequence` 和
  `mismatch_output_index`；最终状态差异返回 `kSnapshotMismatch`。

## CLI

```bash
event_bus_replayer \
  --journal /tradeengine-ord-in \
  --expected-first-seq 1 \
  --max-records 1000000
```

CLI 输出 JSON，包含状态、记录数、输出数、首尾序号、三个摘要、截断标志和
首个差异位置。正常退出码为 `0`，参数或日志打开错误为 `1`，回放或影子比对
失败为 `2`。默认每个标的使用容量 65536 的真实 `matchcore::OrderBook`。

## 修改注意

- 改变 `SequencedOrderCommand` 字段或对齐后必须新建日志，不能读取旧布局。
- 当前实现按单日志读取快照处理，不修改共享内存；应在日志写完、停止在线写入
  后执行离线回放。
- 新增输出类型时，必须同步更新字段比较与语义哈希，不能只更新哈希。
- `ReplayEngine::Apply()` 必须清空并重建单步输出；不能用引擎内残留状态推断
  上一条指令结果。
