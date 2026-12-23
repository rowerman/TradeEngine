# Phase 2 订单簿微基准

## 职责

- 在同一命令流上对比扁平有序档位表和稀疏有序档位表的撮合耗时。
- 测量 4096 条挂单位点快照的建立耗时、分批次数和单步最大耗时。

## 工作负载

- 布局对比使用 50 万条指令；每周期挂入 1000 笔买单，价格分布在 200 个档位，
  再以 1000 笔同价卖单按价格优先全部撮合。
- 快照测试先挂入 4096 笔同价买单，再每次最多导出 256 条，直到位点快照完成。
- 输出中的时间单位为纳秒；布局测试正式测量前先完成一组完整周期预热。

## 构建与运行

```bash
source /home/devtools/env.sh
cmake --preset bench
cmake --build --preset bench --target phase2_order_book_bench
./build/bench/phase2_order_book_bench
```

## 修改注意事项

- 两种档位布局必须处理完全相同的预生成命令，并校验结束时盘口为空。
- 不得把命令生成或结果输出放进布局计时区间。
- 快照每批上限必须与 `MatchingShard::kSnapshotOrdersPerStep` 保持一致；调整上限时
  同步更新基准和 Phase 2 对比报告。
