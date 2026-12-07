# SpscRingBuffer

## 职责

- 在单个生产者线程和单个消费者线程之间无锁传递定长类型的消息。
- 通过读写分离的原子索引、acquire/release 内存序和本地索引缓存降低同步开销。
- 将生产端与消费端的热点字段放在不同缓存行，避免伪共享。

## 依赖关系

- 仅依赖 C++20 标准库。
- 后续由 `Sequencer -> MatchingShard` 和 `MatchingShard -> Egress/Persist` 通道使用。
- 被测试目标通过 `matchcore::matchcore` 公共目标引用。

## 使用约束

- 同一队列只能有一个线程调用 `TryPush`，另一个线程只能调用 `TryPop`。
- `Capacity` 必须是大于等于 2 的 2 的幂；一个槽用于区分满和空，
  有效容量为 `Capacity - 1`。
- 队列不分配堆内存，元素在环形缓冲区槽位中原地构造和销毁。
- 队列销毁前必须先停止并汇合所有生产、消费线程。
