# RaftPDTradeIdRangeAdapter

## 职责

- 将 `raftpd::IdAllocator::AllocateRange(count, first_id, last_id)` 适配为
  `matchcore::TradeIdRangeAllocator`。
- 向 Egress 提供连续、严格递增且不重叠的成交号闭区间。
- RaftPD 状态错误、Leader 切换或返回范围非法时返回 `false`。

## 依赖关系

- 依赖 `EgressRouter` 中抽象的 `TradeIdRangeAllocator` 接口。
- 实现文件依赖 RaftPD `raftpd_metadata` 目标中的 `IdAllocator`。
- 核心 `matchcore::matchcore` 不包含 RaftPD 类型；适配器独立编译为
  `matchcore::raftpd_adapter`。

## 构建方式

适配器默认不构建。使用专用预设：

```bash
source /home/devtools/env.sh
cmake --preset raftpd
cmake --build --preset raftpd
ctest --preset raftpd
```

可通过 `-DRAFTPD_SOURCE_DIR=<path>` 指定 RaftPD 源码目录，通过
`-DRAFTKV_SOURCE_DIR=<path>` 覆盖 RaftPD 使用的 RaftKV 源码目录。未指定
RaftKV 时，优先查找 RaftPD 同级的 `RaftKV`，其次查找 `KV-store`。

## 分配约束

- 请求数量为 0 或超过 `uint32_t` 上限时直接失败，不调用 RaftPD。
- RaftPD 返回成功时必须满足首号非零、末号不小于首号、区间长度等于请求数量。
- 新范围的首号必须大于适配器上一次成功返回的末号。
- 任一项校验失败时保持调用方传入的 `TradeIdRange` 不变。
- 适配器在单线程 Egress 中使用，不提供并发调用保护。

## Egress 联动

- Egress 启动时无法取得首批成交号会抛出 `std::runtime_error`。
- Egress 运行中号段耗尽且适配器获取失败时，当前成交进入待处理状态。
- 待处理成交不会写入 RiskGate、OmsLedger 或 FeedHub，后续输出也不会越过它。

## 修改注意事项

- 不得把 RaftPD 头文件引入 `EgressRouter` 核心接口。
- `Acquire` 失败必须保持输出参数不变，避免 Egress 使用陈旧号段。
- 新增 RaftPD 状态处理时仍需把非 `OK` 状态统一映射为 `false`。
- 修改号段校验时必须保留不重复、不回退和完整区间三个不变量。
