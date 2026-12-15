# F2.3 RiskAwaiter 优化基准

## 结论

在 x86_64 QEMU 虚拟机上，使用 GCC 13.3 Release 构建，基准预热 10000 次后
测量 100000 次完整请求，重复 5 次取中位数：

| 指标 | 优化前 | 优化后 | 变化 |
| --- | ---: | ---: | ---: |
| 堆分配/请求 | 3 | 1 | -66.7% |
| 往返延迟 | 204.1 ns | 174.4 ns | -14.6% |

优化后的 1 次分配来自协程帧本身；`PendingRiskTable` 槽位、完成队列和
`RiskSubmitCallback` 均不再逐请求分配。优化前额外的两次分配来自
`make_shared<PendingEntry>` 和 `unordered_map` 节点。

## 测量方法

- 单线程按 `req_id` 顺序创建、挂起并完成风控等待协程；
- 槽位表在测量窗口前构造，不计入单请求开销；
- 通过替换全局 `operator new` 精确统计 C++ 堆分配；
- 计时覆盖协程创建、挂起登记、`Complete()` 和回调队列排空；
- 优化前结果由相同源码在改造前版本上直接编译得到。

## 复现

```bash
cmake -S OmsLedger -B build-f23-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DOMSLEDGER_ENABLE_FULL_CLUSTER_TEST=OFF \
  -DOMSLEDGER_BUILD_BENCHMARKS=ON
cmake --build build-f23-bench --target risk_awaiter_bench
./build-f23-bench/risk_awaiter_bench
```

绝对值受虚拟化平台内存分配器和原子指令开销影响，应在同一环境中比较优化前后。
