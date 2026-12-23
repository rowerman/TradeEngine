# ShmChannel

## 职责

`ShmPublisher<T>` 与 `ShmSubscriber<T>` 在 `ShmJournal` 的固定槽位布局上提供
单写多读通道。发布端把固定大小对象写入下一个全局序号；每个订阅端维护自己的
读取游标，不修改共享内存中的订阅状态。

## 被调用关系

- 当前由事件总线单测和跨进程验收测试调用。
- 后续由 F4.3 的 Fast-Journal、F4.4 的离线回放器以及 F5 网关调用。
- 发布和订阅只调用 `ShmJournal`；不依赖交易领域模块。Phase 0 Concept 通过
  `TryPush`、`TryPop` 的结构化签名匹配。

## 接口语义

- `ShmPublisher<T>::TryPush(const T&)`：成功提交后返回 `true`。只有只手写者
  使用，且 `T` 的槽位大小必须与日志布局完全一致。
- `ShmSubscriber<T>::TryRead(T&)`：
  - `kOk`：读取一条完整消息并推进游标；
  - `kEmpty`：当前没有新消息；
  - `kOverrun`：游标落后到消息已被覆盖，或槽位正在被覆盖。首次容量覆盖时将
    游标推进到最旧保留消息之前；槽位校验失败时将游标推进到当前已发布边界。
- `ShmSubscriber<T>::TryPop(T&)`：仅在 `TryRead` 返回 `kOk` 时返回 `true`，
  用于满足 Phase 0 `OrderInputChannel`。
- `ShmPublisher<T>` 的 `TryPush` 满足 Phase 0 `EventOutputChannel`。

## 内存序与读取校验

- 写端按 `commit_seq` 失效、序号屏障、64 位原子字负载写入、序号屏障、
  release 提交 `commit_seq`、release 发布 `write_seq` 的顺序执行。
- 读端以 acquire 读取 `write_seq` 和槽位 `commit_seq`，在负载读取前后各校验
  一次提交序号；负载通过 64 位 `atomic_ref` 读取，不直接产生普通字节竞争。
- 槽位容量小于在途消息量时按覆盖语义处理。需要零丢包的使用方必须根据读取
  进度施加背压；本通道不维护跨进程消费者游标表。

## 修改注意

- `ShmSubscriber` 的游标是普通成员，一个实例只允许一个线程读取；多进程或多
  线程订阅应各自创建实例。
- 槽位大小属于共享文件契约。更换 `T` 或改变对齐后必须新建日志，不能复用旧
  文件。
- 读写路径不应引入锁、堆分配或额外对象复制；跨进程比例见
  [20261216-f42.json](../results/20261216-f42.json)。
- 本机 500 万条、1 写 3 读验收为零覆盖、零撕裂：IPC 约 178.7 万条/秒，
  进程内广播队列约 1297.2 万条/秒。双方均限制在途 4096 条；进程内生产者
  更快，因此按“发布到读取”统计的平均驻留时间受排队影响。
