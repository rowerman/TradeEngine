# SpinWaitPolicy 绑核压测

## 结论

在 x86_64 QEMU 虚拟机上，基于 Release 构建重复运行 5 次并取中位数：

- 独立核的 P99.9 队列唤醒延迟由 `kTiered` 的 4838 ns 降至
  `kPinnedBusyWait` 的 2318 ns，降低约 52.1%；
- 同核竞争下，线程上下文切换次数由 66165 降至 335，降低约 99.5%；
- 每消息上下文切换由 1.33064 次降至 0.00670 次。

## 测量方法

`spin_wait_bench` 使用单生产者单消费者环形队列传输 50000 条时间戳消息，
生产间隔为 20 us，消费者使用真实 `SpinWait` 策略轮询：

- `isolated_latency`：生产者与消费者绑定到不同 CPU，测量发布至消费完成的
  P50、P99、P99.9 延迟；
- `context_switches`：在消费者 CPU 上增加短时同核竞争线程，通过线程级
  `getrusage()` 的 `ru_nvcsw + ru_nivcsw` 统计主动与被动上下文切换。

当前环境不允许读取 `perf_event`，因此用内核记录的线程上下文切换计数完成
等效验证。

## 结果

| 场景 | 策略 | P50 ns | P99 ns | P99.9 ns | 上下文切换 |
| --- | --- | ---: | ---: | ---: | ---: |
| 独立核唤醒 | `kTiered` | 861 | 1806 | 4838 | - |
| 独立核唤醒 | `kPinnedBusyWait` | 271 | 673 | 2318 | - |
| 同核竞争 | `kTiered` | 7137 | 13913 | 15362 | 66165 |
| 同核竞争 | `kPinnedBusyWait` | 271 | 1330 | 14306 | 335 |

## 复现

```bash
cmake -S MatchEngine -B build/spin-wait-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DMATCHCORE_BUILD_BENCHMARKS=ON
cmake --build build/spin-wait-bench --target spin_wait_bench
./build/spin-wait-bench/spin_wait_bench
```

压测程序要求进程至少有两个可用 CPU。不同虚拟化平台的暂停指令开销与调度
周期不同，应优先对比同一环境内的两种策略结果。
