# TradeEngine 深度设计理念手册（全 12 模块 · 聚焦“为什么这么设计”）

> 这份文档不罗列干巴巴的字段清单，而是站在**架构师和面试官**的角度，把每一个模块（包括它的关键子模块）背后的**核心问题、备选方案对比、最终取舍理由、当前优势、真实短板与演进方向**彻底讲透。
> 所有事实均基于你的真实源码，**12 个模块无一遗漏**。

---

## 全局第一性原理：为什么整个系统要拆成“双速两层”？

在动手看单个模块前，先记住整个项目最底层的矛盾：**速度与一致性天生互斥**。
- 撮合和盘前风控追求的是 **微秒级延迟、零抖动**，一旦沾上磁盘 `fsync` 或跨机网络 RPC，延迟就会飙升几千倍；
- 账本、资金、订单快照、风控配置追求的是 **强一致、不丢数据、可审计**，断电重启一分钱也不能差。

所以 TradeEngine 在架构上**一刀切开**：
1. **交易引擎核心（热路径）**：`gateway`、`PretradeRisk`、`MatchEngine`、`FeedHub`、`OmsLedger` 的内存状态机 —— 靠**单写线程分片、确定性定序、无锁队列、零堆分配**换极致速度。
2. **分布式 KV 集群（冷/持久路径）**：`RaftKV`、`RaftPD`、`RaftProxy` —— 靠 **Raft 共识、LSM 顺序写、Percolator 2PC、租约与围栏令牌**换强一致和高可用。
3. **桥接与基础设施**：`trading_common`、`event_bus`、`telemetry`、`bridge` —— 解决跨模块怎么传数据、怎么回放排错、怎么观测性能、怎么把整个系统装配起来。

下面逐一拆解每个模块及其核心子模块**为什么非这么设计不可**。

---

## 第一部分：KV 存储集群（`RaftKV` / `RaftPD` / `RaftProxy`）

### 1. `RaftKV` — 分布式强一致 KV 存储引擎
- **核心矛盾**：一个 KV 节点同时面对并发网络请求、Raft 选举/复制/心跳、磁盘日志写入、后台文件合并。如果用传统的“多线程直接锁住状态机”写法，很快就会陷入**死锁地狱**（比如持有 Raft 锁时去发 RPC 或回调上层，回调又反过来调 Raft）。
- **核心设计理念与方案对比**：
  1. **为什么用单线程 Raft Actor（`raft/`）而不是多线程加锁？**
     - 备选方案：给 `current_term`、`log`、`match_index` 加一把大锁。问题在于锁粒度很难把握，很容易把网络 I/O 或 `fsync` 拖进临界区。
     - 最终选择：学 TiKV / etcd-raft，把所有状态修改收敛到**一条 Actor 线程**，外部通过 `MpscQueue<RaftEvent>`（14 种事件的 `variant`）发消息。状态转移完全串行无锁，**从根源上消灭死锁和状态竞态**。
  2. **为什么选 LSM-Tree（`storage/`）而不是 B+ 树？**
     - 交易系统的落盘（行情归档、快照、WAL、账本写入）以**高频追加写**为主。B+ 树每次更新都要随机改磁盘页，写放大严重；LSM-Tree 先写顺序 WAL 再进内存跳表，满了批量顺序刷 SSTable，**把随机写转化成了磁盘最喜欢的顺序写**。
  3. **为什么 `MemTable` 用无锁单写多读跳跃表，而不是 `std::map`？**
     - `std::map`（红黑树）插入时会做树旋转，如果另一个线程正在并发读，读端一定会看到断链或环，必须加读锁。跳跃表**只增不旋转**，写端只要先填好新节点 `next` 再从底层往上 `release` 发布，读端就能全程无锁遍历。
  4. **为什么要做 `GroupCommit`（群提交）和 `ReadIndex`？**
     - 每条提议单独 `fsync` 磁盘最多跑几百 QPS；把 200μs 内最多 64 条提议打包一次 `fsync`，吞吐量直接翻几十倍。
     - 强一致读如果也走写 Raft 日志，磁盘白白多写一份；`ReadIndex` 只需发一轮轻量心跳确认自己还是多数派承认的 Leader，等状态机追上 `read_index` 再读本地，**零磁盘写换线性一致性**。
  5. **为什么快照用 Linux `::link()` 硬链接，而不是复制文件？**
     - 订单簿和账本大了以后，拷贝几百 MB SSTable 会严重拖慢磁盘 I/O。SSTable 一旦写完就是不可变文件，硬链接只加一个目录项引用计数，**几乎零耗时零额外空间**。
  6. **为什么需要 `SessionTable`（`server/`）？**
     - 网络超时时客户端不知道上次 `Put` 到底成功没有，只能重试。记录 `client_id -> last_seq_num` 并随状态机持久化，就能做到**即使切主重启，重试也不会重复执行**。
  7. **为什么网络层（`net/`）自己写 `epoll` ET + `timerfd` + `eventfd`？**
     - 不引入庞大的第三方事件循环库（如 libevent/Boost.Asio），用 Muduo 经典的 `Channel::Tie(weak_ptr)` 解决异步回调里的连接悬垂指针问题，可控、轻量、面试讲得清。
- **优势**：一致性语义扎实（Pre-Vote、GroupCommit、ReadIndex、Session 幂等）、存储与共识分层清晰、崩溃恢复完整。
- **真实不足与改进方向**：
  - `RaftKV` 单进程目前还是**单 Raft 组**，真正的多分片扩展（Multi-Raft）还没做到进程内；
  - `common/mpsc_queue.h` 底层仍是 `mutex + condvar`，在突刺流量下有唤醒抖动，可升级为无锁 MPSC；
  - `storage/lru_cache.cc` 只有一把全局锁，多核并发读热块时会竞争，应分 16~64 片；
  - `net/buffer.cc` 是线性 `resize`，`EventLoop::QueueInLoop` 没有合并 `eventfd` 唤醒写入。

### 2. `RaftPD` — 分布式控制面与总调度室
- **核心矛盾**：如果每个节点都各自管路由、各自发时间戳、各自决定怎么迁移副本，分布式系统就会彻底失控；但如果把**所有高频请求（比如每次事务拿时间戳、每次下单拿订单号）都塞进 PD 的 Raft 日志**，PD 马上就变成全集群性能瓶颈。
- **核心设计理念与方案对比**：
  1. **为什么把控制面独立成 `RaftPD`，并直接复用 `RaftKV` 的底层库？**
     - 把数据面（KV 读写）和控制面（元数据、路由、调度、发号）分离，符合 TiDB/TiKV 经典架构；直接复用 `RaftKV` 的 `EventLoop`/`RpcServer`/`RaftNode`，避免同一仓库里维护两套 Raft 和两套网络库。
  2. **为什么要设计 `LeaseManager`（3s 租约）+ `TsoAllocator`（位打包原子）和 `IdAllocator`（1000 批预申请）？**
     - **核心思想是“批处理换吞吐，持久化换不回退”**：把 1000 次 Raft 写合并成 1 次，平时全在内存里用一条原子 CAS 指令发号。即使 PD 突然宕机切主，新主从 Raft 恢复出的时间上限和 ID 上限一定大于旧主已经发出去的值，**绝不会发出重复 ID 或倒退时间戳**。
  3. **为什么 `PdServer` 要挂 4 线程 `TaskExecutor`？**
     - 网络 `EventLoop` 是单线程的，如果 RPC 处理函数直接在里面阻塞等待 Raft 多数派提交，整个 PD 的心跳和查询都会卡死。用 `TaskExecutor` 把阻塞等待卸载出去，保证网络收发丝滑。
  4. **为什么要把 `Checker/Scheduler` 和 `OperatorController` 拆开？**
     - “**发现问题**”（副本少了、Leader 倾斜了、Region 超 64MiB 了）和“**怎么安全地一步步修好**”（先加 Learner、再 Promote、再 TransferLeader、最后删旧节点，且同一 Region 同时只能有一个调度任务、30s 超时清理）是两件复杂度完全不同的事。拆开后可以随时新增调度策略而不会互相打架。
  5. **为什么 `MetadataStateMachine` 里顺手放了 `leader_leases_`？**
     - 交易核心 `MatchEngine` 主备切换需要一个**权威的第三方裁判**来发递增的 `term_epoch`（围栏令牌）。既然集群里已经有强一致的 `RaftPD`，直接复用它做租约仲裁，省去再部署一套 ZooKeeper/etcd。
- **优势**：发号极快且防回退、`RegionEpoch` 严防过期心跳覆盖路由、调度架构可扩展、一站式提供撮合主备租约。
- **真实不足与改进方向**：
  - `ClusterInfo` 和 `MetadataStateMachine` 都用了一把粗粒度 `std::shared_mutex`，热点路由查询建议改为 COW 无锁快照；
  - `IdAllocator::AllocateRange` 在余量不足时会丢弃旧批尾巴，导致 ID 不连续小空洞；
  - `TsoAllocator` 租约耗尽时若后台续租慢了一拍会直接报超时，应改为消耗过半（50%）就提前异步续租；
  - `pd_kv_agent` 是外挂进程每 200ms 轮询 `KvStatus`，未来 Multi-Raft 落地后应把心跳客户端直接内嵌进 RaftKV。

### 3. `RaftProxy` — C++20 协程网关与分布式事务协调器
- **核心矛盾**：账本清算（`OmsLedger`）需要**跨多个键的原子事务**（同时改买方钱、卖方钱、买方仓、卖方仓、成交记录），而底层 `RaftKV` 只提供单键/单分片原子写。此外，一笔跨键事务包含查路由、取 TSO、Prewrite、遇锁解析、Commit 好几步异步网络 RPC，用传统回调函数写代码根本没法维护。
- **核心设计理念与方案对比**：
  1. **为什么选用 Percolator 风格 2PC，而不是传统集中式锁管理器（2PL）？**
     - 集中式事务协调器一旦挂掉，所有事务状态就丢了，锁永远解不开。Percolator 把事务的**“生死决定权”压在 Primary 键身上**——锁就写在 RaftKV 里（`L_` 键），就算 Proxy 节点瞬间爆炸，其他客户端遇到锁只需要查 Primary 的 `W_` 提交记录，就能自己决定是帮它前滚（Roll-Forward）还是超时回滚（Roll-Back）。**Proxy 因此可以保持无状态、随时水平扩容！**
  2. **为什么时间戳要“按位取反”编码进键里（`MvccCodec`）？**
     - LSM-Tree 的键是按字典序升序排列的。如果直接存时间戳，查最新版本需要跳到键尾部往前翻；把 `UINT64_MAX - ts` 以大端字节序拼在后面后，**最新的版本永远排在最前面**，正向 `Seek` 第一条直接命中。
  3. **为什么不惜写一整套 C++20 协程基础设施（`Task`/`WhenAll`/`RpcAwaiter`）？**
     - 把多层嵌套的异步回调拍平为顺序代码；更关键的是，专门在 `Task` 里设计了 `thread_local TaskDispatchQueue*` 蹦床，解决了 ASan/TSan 下尾调用优化失效导致协程栈溢出的经典工程坑。
  4. **为什么要给 `RegionCache` 加 Singleflight？**
     - 某个热点 Region 发生切主或过期时，瞬间会有上千个请求同时缓存未命中。没有 Singleflight，这上千个请求会一起砸向 `RaftPD` 造成惊群；有了 Singleflight，只放第 1 个请求去问 PD，其余 999 个原地 `co_await` 等同一个结果。
  5. **为什么要有 `CircuitBreaker`（熔断器）和 `RespParser` 显式栈？**
     - 后端某个 KV 节点卡死时，继续重试只会耗尽所有协程和内存；三态熔断器让它快速失败，等 1 秒再放 1 个探测请求尝试恢复。
     - `RespParser` 不用递归函数而用显式 `ArrayFrame` 栈，防止恶意超深嵌套的 Redis 请求把线程调用栈打爆。
- **优势**：无状态事务协调、异步代码可读性极高、自带防击穿/熔断/限流、兼容 RESP2 生态。
- **真实不足与改进方向**：
  - `Task` 每个协程帧都走堆分配，高频下可重载 `promise_type::operator new` 接对象池；
  - `ProxyServer` 目前只跑在单 `EventLoop` 上，且 `WhenAllState`/`CircuitBreaker`/`TokenBucketRateLimiter` 仍带 `std::mutex`；
  - 缺少 MVCC 过期版本（老的 `D_`/`W_`）的后台 GC 机制，长期运行磁盘会膨胀。

---

## 第二部分：交易引擎核心（`gateway` / `PretradeRisk` / `MatchEngine` / `FeedHub` / `OmsLedger`）

### 4. `gateway` — 外部接单网关与行情网关
- **核心矛盾**：外部网络环境极其不可信（粘包拆包、脏数据、暴力刷单、密码泄露风险、断线重连丢包），而内部撮合核心只想要**绝对干净、定长、低延迟**的指令流；行情分发既要像喇叭一样瞬间广播给成千上万个客户端，又要能帮偶尔丢包的客户端把漏掉的帧补齐。
- **核心设计理念**：
  1. **协议（`protocol/`）、会话逻辑（`SessionFSM`）、网络 I/O（`OrderEntryGateway`）三层彻底解耦**：状态机完全不碰 socket，这意味着不用起真实 TCP 服务器就能对登录、断线重连、序号错乱、重传请求做 100% 确定性单元测试。
  2. **定长紧凑大端二进制 + CRC32**：抛弃 JSON/Protobuf 等自描述变长格式，用固定字节结构体（`#pragma pack(1)` + `std::bit_cast`）实现零堆分配编解码。
  3. **密码用完立即 `explicit_bzero` 抹零**：普通 `memset` 可能被编译器当作“死存储”优化删掉，`explicit_bzero` 强制擦除内存里的登录凭证，防核心转储（core dump）泄露。
  4. **整数纳令牌限流（`TokenBucketRateLimiter`）**：不用 `double` 算令牌补充，把 1 个令牌放大成 `10^9` 个整数纳令牌，彻底消除浮点累计误差。
  5. **行情双通道分离（`MarketDataGateway`）**：**实时增量走 UDP 组播**（一对多极速推送，不怕某个慢客户端拖垮发送端）；**补包和查初始盘口走 TCP 控制面**（带一致水位与 CRC32 的 Top-10 快照 + `GapFill` 区间重传）。
  6. **旁路合规审计 `DropCopyTap`**：审计下游通常很慢，绝不能挡在撮合发回报的主路上；单独开一个旁路游标，遇到背压就在本地暂存 `pending_` 按原序号重试，既不丢审计也不拖慢交易。
- **优势**：边界清晰、零堆编解码、断线重连无缝接管与补发、合规与安全意识到位。
- **真实不足与改进方向**：
  - `OrderEntryGateway` 用 `std::vector::erase` 搬移缓冲区、用 `mutex + deque` 接回报，应换成环形缓冲和无锁 MPSC；
  - `SessionFSM::output_cache_` 是 `std::deque` 线性查找重传区间，换定长环形数组可做到 O(1)；
  - `MarketDataGateway` 的 `history_`（65536 条）用 `std::map` 产生大量红黑树堆节点，且 `epoll_wait` 默认 1ms 超时引入空闲唤醒延迟，后续应改定长环并增加 `sendmmsg`/`SO_BUSY_POLL`/绑核选项。

### 5. `PretradeRisk` — 账户分片无锁盘前风控
- **核心矛盾**：每一笔下单和撤单都必须过涨跌停、价格笼子、限频、撤单率、防自成交、资金/持仓冻结这一堆检查，而且要**绝对准确不能放行超买超卖**；同时风控规则又要在盘中随时热更新，不能重启交易系统。
- **核心设计理念**：
  1. **为什么按账户分片（`account_id % M`），而撮合按标的（`symbol_id % N`）分片？**
     - 风控关心的是**“这个账户还有多少钱、发了多少单、会不会自己成交自己”**，按账户分片后，同一账户的所有状态永远只在一个线程里读写，**零锁！**
     - 撮合关心的是**“这只股票的买卖盘怎么配对”**，按标的分片后，同一只股票的订单簿永远只在一个线程里读写，**零锁！**
     - 这就是交易系统里最经典的**“正交分片”设计**。
  2. **为什么用编译期 `RiskPipeline`（`std::tuple` + 折叠表达式）而不是多态基类？**
     - 热路径每笔订单都要跑 6 条规则，虚函数跳转不仅慢还阻断编译器内联优化。编译期静态展开直接变成顺序代码，短路求值。
  3. **为什么 6 条规则要把 `BalanceRule` 放在最后？**
     - 前 5 条（撤单率、限频、涨跌停、价格笼子、防自成交）全都是**只读校验**，唯一会修改账户资金/持仓的 `BalanceRule` 放最后。这样只要前面任何一条拒绝，**零回滚成本直接拒单返回**。
  4. **为什么要“先落盘 RaftKV，再切换 `DoubleBuffer<RiskConfig>`”？**
     - 先落盘保证万一风控重启，新规则不会丢；双缓冲保证热路径查规则**连一把读写锁都不需要**，读端永不被写端堵住。
  5. **为什么市价买单冻结资金要用 `upper_limit_price`（涨停价）？**
     - 市价单下单时不知道最终成交价是多少，如果按当前最新价冻结，万一盘口被吃穿成交在涨停价就会导致账户穿仓；按涨停价保守冻结，成交后再退还价格改善的差价，**宁可多冻不可穿仓**。
- **优势**：正交分片零锁、编译期零虚调用、零浮点 `__int128` 精算、规则热更新安全。
- **真实不足与改进方向**：
  - `SlidingWindowCounter::Count()` 每次线性遍历全部 1000 个桶（应维护滚动总和做到 O(1)）；
  - `RateLimitRule` 里重复做了 `CancelRatioRule` 的撤单率检查；
  - `BalanceRule` 对市价买单重复查找了一次 `symbol_limits`；
  - 账户/持仓/活跃订单容器还是 `std::unordered_map`，多分片还共享一个 MPSC `DecisionQueue`（改每分片 SPSC 更干净）。

### 6. `MatchEngine` — 确定性零堆分配撮合引擎
- **核心矛盾**：撮合是整个系统的性能皇冠，既要微秒级甚至亚微秒级撮合，又要能**在主节点瞬间宕机时不丢状态地切换给备节点**，还要能**定期保存订单簿快照而不让撮合停顿**。
- **核心设计理念**：
  1. **为什么坚持经典三段流水线：`Sequencer` → `MatchingShard` → `EgressRouter`？**
     - 这是 LMAX Disruptor 思想的落地：**全局定序（Sequencer）只做一件极轻的事——发连续递增 `seq_num` 并分发**；最重的撮合计算按标的分片并行跑在多个 `MatchingShard` 里；输出聚合（`EgressRouter`）统一发连续 `trade_id` 和 `feed_seq_num`。
     - **最大收益是“绝对确定性”**：只要输入命令序列完全一致，撮合出来的结果在任何机器、任何时刻都逐比特一模一样！这一个特性**同时免费赠送了崩溃恢复、影子回放校验、以及主备热切换（HA）三大核心能力**。
  2. **为什么订单簿稳态下要追求“零堆分配”？**
     - 通用 `new`/`malloc` 内部有全局锁、空闲链整理和缺页中断，平均耗时虽快但 P99.9 尾延迟极其毛刺。通过 `OrderPool`（PMR 栈内大块 + `null_memory_resource` 禁回退堆）+ 侵入式 `OrderNode` + `PriceLevelTable` + `FlatOrderIndex`，**撮合热路径稳态零 `malloc`**。
  3. **为什么 `PriceLevelTable` 要把 `slots_` 和 `ordered_` 拆开？**
     - 如果直接把 `PriceLevel` 对象放进 `std::vector` 排序，每次插入新价位导致元素搬家，所有挂在该价位订单身上的 `OrderNode::level` 指针就全变野指针了！拆成“永不搬家的槽位数组”+“可平移的下标数组”，既保住指针安全，又享受连续内存二分查找的高缓存命中。
  4. **为什么要费劲写 `FlatOrderIndex` 双位图 COW 懒快照？**
     - 如果直接停下撮合把几万张订单全拷贝一遍再落盘，盘中会出现几十毫秒的“冻结毛刺”。用双位图 `snapshot_bits_ = active_bits_` 拍快照只需 O(1) 瞬间完成，后续只有真正被修改/撤销的订单才懒保存旧副本，撮合几乎无感。
  5. **为什么 `KvSnapshotStore` 要用“代际原子提交”（写新代 → 提交 meta → 删旧代）？**
     - 如果直接覆盖写同一批 key，写到一半进程崩了就会留下一半新、一半旧的脏快照。把 `meta` 放到**最后一步**才更新成新 `snap_id`，崩溃时要么读到完整的旧代，要么读到完整的新代。
  6. **为什么备节点要 `Silent Egress`（静默输出）？**
     - 备节点如果一边回放一边也向外发成交回报，下游就会收到双份回报。平时只推进内存订单簿和 `last_applied_seq_`，拿到 RaftPD 的新 `term_epoch` 租约才开闸打标输出，实现零重复无缝接管。
- **优势**：极致低延迟、确定性可回放、零停顿增量快照、工业级 HA 围栏设计。
- **真实不足与改进方向**：
  - `RaftPdLeaseRpcTransport` 每次获取/续租 RPC 都要临时新建线程、`EventLoop` 和 TCP 连接（应改为复用常驻长连接）；
  - `PriceLevelTable` 面对极端深盘口时下标数组平移是 O(N)；
  - `FlatOrderIndex::PreserveBeforeMutation(OrderNode*)` 多做了一次哈希查表（可在 `OrderNode` 缓存槽位下标）；
  - `RaftKvSnapshotKvClient::Apply` 是逐条同步写入，未批量化。

### 7. `FeedHub` — 行情加工、分发与冷热分离中心
- **核心矛盾**：行情的读者极其杂乱——既有要求极速读取的策略线程、有外部行情网关、还有偶尔因为 GC/网络慢了半拍的订阅者。**铁律是：绝不能让任何一个慢读者拖慢或阻塞行情生产者。**
- **核心设计理念**：
  1. **热路径用“覆写式 SPMC `BroadcastRingBuffer`”而非传统阻塞队列**：队列满了生产者不会等，直接覆写最老的槽位；慢读者自己靠奇偶 Seqlock `version_` 和 `write_seq - Capacity` 检测出 `kOverrun` 并跳过丢弃的旧帧，自己追上最新行情。
  2. **`L2OrderBook` 用 `DoubleBuffer` + `DeltaAffectsTopN` 快路径**：大多数挂单/撤单发生在十档之外，此时根本没必要重建 Top-10 快照，只更新序号即可；读端查盘口全程零锁。
  3. **冷热彻底分离**：历史日线导入（DuckDB）、KV 归档、缺口恢复全扔进冷路径 `std::jthread`，不沾实时行情线程。
  4. **事务性恢复合并**：断序时先清空对外快照免得别人拿残缺盘口交易，同时缓存实时增量到 `pending_*`，等快照+WAL 拉完在**副本上合并排序并全部校验合法**后，再一次性原子切换回 `kNormal`。
- **优势**：生产者永不阻塞、策略读十档零锁、财务/K线溢出检查严密、冷热边界清晰。
- **真实不足与改进方向**：`KvMarketStore::pending_gaps_` 只放内存重启丢失；`UpdateCheckpoint` 读后写存在并发竞态；`BroadcastRingBuffer::Slot` 未逐槽 64B 对齐；`L2OrderBook` 底层还是 `std::map`；`CompleteTradeRecovery` 重放了两遍。

### 8. `OmsLedger` — 协程订单流水线与分布式账本管理
- **核心矛盾**：订单从收到到回报之间，要跨越“等风控 → 落盘挂单 → 发撮合 → 收成交 → 分布式 2PC 双边清算”好几个异步阶段；同时它又是**管钱的总账房**，绝不允许出现“内存扣了钱但数据库没扣”或者“重复扣两次钱”。
- **核心设计理念**：
  1. **为什么接单流水线要用 C++20 协程（`OrderCoroPipeline` + `RiskAwaiter`）？**
     - 如果用线程池同步阻塞等风控，并发一上来几千个线程光上下文切换就能把 CPU 拖死。用协程挂起，风控回来后再经 SPSC `CompletionQueue` 唤醒，**少量线程就能支撑海量在途订单**。
  2. **为什么绝不在风控回调线程里直接 `resume()` 协程？**
     - 直接在回调线程恢复协程，不仅会把慢逻辑（比如写账本）拉到风控线程上执行，还可能造成重入死锁。先丢进 SPSC `CompletionQueue` 交回调度线程唤醒，职责边界极其干净。
  3. **为什么要把 `OrderStateMachine` 的更新放在分布式事务 Commit 成功之后？**
     - 典型的 **Write-Ahead / Copy-on-Candidate** 原则：先拷贝一份候选状态机校验合法，再去 `RaftProxy` 走 2PC 提交。提交失败就不覆盖内存，绝不出现“内存和账本不一致的幽灵账”。
  4. **为什么要做 4 层幂等防重？**
     - 入口 `IdempotencyGuard` 防重复下单；`OrderStateMachine::processed_trade_ids_` 防重复处理同一笔回报；`LedgerWorkingOrderStore` 跳过已落盘同单；`SettlementEngine` 查 `trade_key` 防重复清算。分布式系统里**“网络一定会重试”**，每一层都要自己守住幂等。
  5. **为什么要有 `EpochFence`？**
     - 主备切换时，旧主可能经历短暂卡顿后醒来又发出一批旧 `term_epoch` 的回报。`EpochFence` 只认越来越大的 epoch，旧主回报纳秒级拦截丢弃。
  6. **为什么清算（`SettlementEngine`）要专门处理“自成交别名”和 `__int128`？**
     - 同一个账户既是买方又是卖方时，如果按“先读买方再读卖方、写回买方再写回卖方”，第二次写就会把第一次的修改覆盖掉！专门识别别名合并到同一账户记录上更新，再用 128 位整数算金额和加权成本，保证分毫不差。
- **优势**：异步协程优雅、热路径回调零堆分配、防 ABA 设计严谨、财务与一致性极其严密。
- **真实不足与改进方向**：
  - `ReportDispatcher` 每次处理回报都值拷贝整个 `OrderStateMachine`（连带拷贝不断增长的 `processed_trade_ids_` 哈希集合）；
  - `ReportDispatcher::orders_` 终态订单永不清理淘汰；
  - `RaftProxyLedgerTransaction::ScanPrefixAsync` 先扫 `"W_"` 再逐键发 `Get` RPC（存在 **N+1 往返**）；
  - `AsyncPersistenceWorker::CommitBatch` 用 `while (!task.Done()) yield();` 空转等待协程。

---

## 第三部分：基础设施与串联层（`trading_common` / `event_bus` / `telemetry` / `bridge`）

### 9. `trading_common` — 全项目公共 ABI 契约库
- **为什么这么设计**：作为纯头文件库（INTERFACE），它把所有模块都要传的事件定义成**固定大小、64B 缓存行对齐、可平凡拷贝（`is_trivially_copyable_v`）**的结构体，并用 `static_assert` 在编译期锁死 `sizeof`/`alignof`/`offsetof`。这样任何结构体都能直接 `memcpy` 进共享内存和无锁队列，**零序列化开销**；同时用 4 位定点整数 `Price` 彻底把浮点数踢出交易系统。
- **不足与改进**：`ToFixedPrice` 内部仍用 `double` 中转；`MatchEvent` 固定 256B 对 128B 的 Ack/Cancel/Reject 浪费一半空间。

### 10. `event_bus` — POSIX 共享内存事件总线与确定性影子回放
- **为什么这么设计**：进程内队列不能跨进程解耦，而 Socket/TCP 走内核协议栈太慢。基于 `shm_open` + `mmap` 的 `ShmJournal` 让独立进程之间也能零拷贝纳秒/微秒级传数据；每槽独占 64B `commit_seq` + Seqlock 双检保证绝不读到写了一半的脏数据；重启时顺着扫连续 `commit_seq` 就能自动恢复写位置。配套的 `DeterministicReplayer` 把同一份日志同时喂给两个 `OrderBook`，逐字段 + FNV-1a 哈希对比，是抓取“极难复现的非确定性 Bug”的利器。
- **不足与改进**：`SlotOffset` 用了 `% capacity_` 而非 `& (capacity_ - 1)`；`seq_cst` 栅栏偏重；仅支持单写；影子回放哈希包含墙钟时间戳。

### 11. `telemetry` — 低开销观测与实时调度工具库
- **为什么这么设计**：传统的打日志或 `std::vector` 存延迟样本在高频下会严重污染被测系统（观测者效应）。`telemetry` 用 Q32 定点 `__rdtsc()`（零浮点、免系统调用）打点，用固定 7424 桶 `HdrHistogram`（恒定 ~58KB 内存）算 P99.99，用独立 `nice=19` 后台线程跑 Prometheus HTTP 抓取，彻底做到**监控绝不拖慢交易**。
- **不足与改进**：**目前尚未接入主链路任何模块**；`LatencyWindow` 相邻桶未隔行存在多核伪共享风险。

### 12. `bridge` — 总装车间、冷启动恢复守门员与全局审计员
- **核心判断：它目前仍有极高价值，并非废弃代码**。根目录 `CMakeLists.txt` 默认无条件构建它，它是唯一把 8 大核心/存储模块装配成可运行 `tradecore_server` 的组合根。
- **为什么这样设计**：
  - `RecoveryOrchestrator` 把“健康探测（`std::latch(3)` 并行）→ ID 探测 → 账本导出校验 → 订单簿 WAL 重放验未交叉 → 开闸接单”固化成不可跳过的 5 步铁律，防止系统“带病启动”。
  - `SystemInvariantAuditor` 用独立的只读视角校验 **资金守恒、持仓守恒、L2 镜像一致、三方成交量一致** 四大不变量，是整个交易系统的“终极账目防线”。
  - `AShareReplayDriver` 驱动 A 股全天 6 阶段 16 种场景，把系统真实跑通验证。
- **真实不足与改进方向**：
  - **重要 Bug 提示**：`TradingRuntime::submission_tasks` 容器只增不减，直到 `Shutdown()` 才释放，在常驻 `tradecore_server` 中会导致内存持续增长！
  - `full_cluster_main.cc`（2805 行）过于臃肿，应拆分为服务端入口、适配器库、混沌测试驱动；
  - `runtime_traits.h` 的 `TransportTag::ShmBus` 尚未实现，`RunResidentService` 里硬编码了 `ZeroFeeProvider`。
