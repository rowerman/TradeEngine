# F2.4 ReportDispatcher 无锁队列基准

## 结论

在 x86_64 QEMU 虚拟机上，使用 GCC 13.3 Release 构建，预热 10 万笔后，
由 1 个生产线程和 1 个消费线程传递 100 万笔 `OrderAckEvent`，队列容量为
8192。相同程序各运行 5 次取中位数：

| 指标 | 改造前 | 改造后 | 变化 |
| --- | ---: | ---: | ---: |
| 事件吞吐 | 1.783 M/s | 7.587 M/s | +325.5% |
| 入队 P50 | 138 ns | 75 ns | -45.7% |
| 入队 P99 | 2518 ns | 257 ns | -89.8% |
| 消费 P50 | 151 ns | 67 ns | -55.6% |
| 消费 P99 | 2476 ns | 266 ns | -89.3% |

改造前的入队、消费路径分别使用 `std::mutex` 配合
`std::condition_variable` / `std::condition_variable_any`；改造后两条路径只
访问预分配槽位和原子进度，满队列与空队列等待使用 `SpinWait` 退避，不进入
互斥锁或 futex 等待。

## 测量方法

- 构造容量为 8192 的 `ReportDispatcher`，生产线程和消费线程通过
  `std::barrier` 同步后开始 100 万笔传输；
- 生产端计时覆盖 `Enqueue()`，包含满队列反压等待；消费端计时覆盖
  `WaitPop()`，包含空队列等待；
- 消费端逐笔校验序号和 FIFO，任何丢失、重复或错序都会终止基准；
- 计时使用 `std::chrono::steady_clock`，不记录构造与线程创建时间；
- 改造前数据由相同基准源码在改造前实现上直接编译得到。

虚拟化调度仍可能抬高最大单次耗时，因此表内使用中位数和 P99 比较主路径。

## 复现

```bash
cmake -S OmsLedger -B build-f24-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DOMSLEDGER_ENABLE_FULL_CLUSTER_TEST=OFF \
  -DOMSLEDGER_BUILD_BENCHMARKS=ON
cmake --build build-f24-bench --target report_dispatcher_bench
./build-f24-bench/report_dispatcher_bench
```

默认执行 10 万笔预热和 100 万笔测量；可用
`./report_dispatcher_bench <events> <capacity>` 调整参数。结果应在同一主机、
同一构建类型下比较。
