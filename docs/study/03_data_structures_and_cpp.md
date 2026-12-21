# TradeEngine 全部自定义高性能数据结构（缩略代码/伪代码全覆盖版）& C++ 新特性例解

> **承诺：一个不漏！** 本手册完整收录全仓库 **12 个模块、全部 40+ 个自定义数据结构**，逐一给出：
> - **准确文件路径**
> - **缩略 C++ 定义 / 核心算法伪代码**
> - **为什么不用 STL + 内存对齐 / 缓存行 / 无锁细节**
> 并在第二部分给出 **C++17/20 与 Linux 底层技术**的真实代码对比与大白话讲解。

---

## 第一部分：全 12 模块自定义高性能数据结构全覆盖

### 一、`RaftKV`（15 个数据结构）

#### 1. `Slice`（`RaftKV/include/raftkv/common/slice.h`）
- **为什么不用 `std::string`**：跨 WAL/MemTable/SSTable/RPC 传递字节切片时避免反复堆拷贝；且允许从可能为空的 `const char*` 安全构造。
```cpp
class Slice {
    std::string_view view_; // 仅 16B：ptr + len，零拥有、零拷贝
public:
    Slice(const char* s) : view_(s ? s : "") {}
    int compare(const Slice& b) const noexcept { return view_.compare(b.view_); }
    bool starts_with(Slice p) const noexcept { return view_.starts_with(p.view_); }
};
```

#### 2. `MpscQueue<T>`（`RaftKV/include/raftkv/common/mpsc_queue.h`）
- **面试避坑**：⚠️ 这是 **互斥锁 + 条件变量 + `std::deque`** 的阻塞队列，**不是无锁队列**！靠 `PopBatch` 一次加锁抽干整批事件摊薄锁开销。
```cpp
template <typename T>
class MpscQueue {
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<T> q_;
public:
    void Push(T v) { { std::lock_guard lk(mu_); q_.push_back(std::move(v)); } cv_.notify_one(); }
    void PopBatch(std::vector<T>& out) {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [&] { return !q_.empty() || stopped_; });
        out.insert(out.end(), make_move_iterator(q_.begin()), make_move_iterator(q_.end()));
        q_.clear();
    }
};
```

#### 3. `Buffer`（`RaftKV/include/raftkv/net/buffer.h` + `src/net/buffer.cc`）
- **为什么自定义**：O(1) 移动下标消费字节；前面预留 `kCheapPrepend=8B` 直接在原地填包头；`ReadFd` 用 `::readv()` 同时读进缓冲尾部和栈上 64KiB `extra_buffer`，一次 syscall 搞定大包。
```cpp
// [ 0..reader_ ] 已消费/预留 | [ reader_..writer_ ] 可读数据 | [ writer_..end ] 可写空位
ssize_t Buffer::ReadFd(int fd) {
    char extra[65536];
    struct iovec vec[2] = { {WritePtr(), WritableBytes()}, {extra, sizeof(extra)} };
    ssize_t n = ::readv(fd, vec, 2); // 聚集读：1 次系统调用收满！
    if (n > WritableBytes()) Append(extra, n - WritableBytes());
    else writer_index_ += n;
    return n;
}
```

#### 4. `TimerQueue`（`RaftKV/include/raftkv/net/timer_queue.h`）
- **为什么自定义**：标准小根堆不支持 O(1) 删除中间元素。加 `cancelled_ids_` 做**懒删除**，并把所有定时器合并到**同一个 Linux `timerfd`** 上交给 `epoll` 监听。
```cpp
struct TimerEntry { SteadyTime when; uint64_t id; Callback cb; /* operator> 构成小根堆 */ };
// 取消：O(1) cancelled_ids_.insert(id);
// 触发：弹出过期堆顶，若在 cancelled_ids_ 中直接丢弃，否则执行 cb。
```

#### 5. `SkipList`（`RaftKV/include/raftkv/storage/skiplist.h` + `src/storage/skiplist.cc`）
- **为什么不用 `std::map`**：红黑树插入需要旋转，没法做**单写多读无锁**。跳跃表只增不旋转，最多 12 层（`xorshift32` 概率 1/4），自底向上 `release` 发布 `next` 指针。
```cpp
struct Node {
    InternalKey key;
    std::array<std::atomic<Node*>, 12> next; // 固定 96B 指针数组
};
// 单写线程插入：
for (int i = 0; i < height; ++i) {
    x->next[i].store(prev[i]->next[i].load(relaxed), relaxed); // 先填好自己
    prev[i]->next[i].store(x, release);                        // 再从下往上 release 发布
}
// 任意多读线程：只用 acquire 沿 next 遍历，全程零锁！
```

#### 6. `InternalKey`（`RaftKV/include/raftkv/storage/internal_key.h`）
- **排序规则**：`user_key` **升序** → `sequence` **降序** → `ValueType` **降序**（`kValue=1 > kDeletion=0`）。查 key 时最先命中的永远是最新版本或最新墓碑。
```cpp
enum class ValueType : uint8_t { kDeletion = 0, kValue = 1 };
struct InternalKey {
    std::string user_key;
    uint64_t sequence = 0; // 点查 Seek 时用 UINT64_MAX 保证排在最前
    ValueType type = ValueType::kValue;
    bool operator<(const InternalKey& rhs) const noexcept {
        if (user_key != rhs.user_key) return user_key < rhs.user_key; // 1. user_key 升序
        if (sequence != rhs.sequence) return sequence > rhs.sequence; // 2. seq 降序（新版在前）
        return static_cast<uint8_t>(type) > static_cast<uint8_t>(rhs.type);
    }
};
```

#### 7. `MemTable`（`RaftKV/include/raftkv/storage/memtable.h`）
- 包裹 `SkipList` + 原子 `last_sequence_` + `has_writes_` + `approximate_memory_usage_`。墓碑存空 value。
```cpp
class MemTable {
    SkipList table_;
    std::atomic<uint64_t> last_sequence_{0};
    std::atomic<bool> has_writes_{false};
    std::atomic<std::size_t> approx_mem_bytes_{0};
public:
    void Add(uint64_t seq, ValueType type, Slice key, Slice value) {
        table_.Insert(InternalKey{key.ToString(), seq, type}, value);
        last_sequence_.store(seq, std::memory_order_release);
        has_writes_.store(true, std::memory_order_release);
        approx_mem_bytes_.fetch_add(key.size() + value.size() + sizeof(Node), relaxed);
    }
};
```

#### 8. `BloomFilter`（`RaftKV/include/raftkv/storage/bloom_filter.h`）
- 8B 头（`magic=0x42464C54U` + `bit_count`）+ 位图；`10 bits/key`、7 个哈希位置，双重哈希公式：`h_i = (fnv1 + i * (fnv2 | 1)) % bit_count`（`| 1` 保证步长为奇数）。误判率约 1%，查不存在的 key 省下一次磁盘 `pread`。
```cpp
bool MayContain(Slice key) const {
    uint64_t h1 = Fnv1a64(key, 0);
    uint64_t h2 = Fnv1a64(key, 0x9E3779B97F4A7C15ULL) | 1ULL; // 奇数步长避免循环退化
    for (int i = 0; i < 7; ++i) {
        uint64_t bit = (h1 + i * h2) % bit_count_;
        if ((bits_[bit >> 3] & (1u << (bit & 7))) == 0) return false; // 有一位为 0 就肯定不存在
    }
    return true;
}
```

#### 9. `LRUCache`（`RaftKV/include/raftkv/storage/lru_cache.h`）
- `std::list<Entry>` + `std::unordered_map<Key, list::iterator>` + 全局 `std::mutex`。特点：按**字节预算**（`64 + key.size + val.size`）淘汰而非按条数，`splice` 提升热点节点 O(1)。
```cpp
class LRUCache {
    using EntryList = std::list<std::pair<std::string, std::string>>;
    std::mutex mu_;
    EntryList lru_; // 头部=最新使用，尾部=最久未用
    std::unordered_map<std::string, EntryList::iterator> index_;
    std::size_t usage_bytes_ = 0, capacity_bytes_;
    void EvictIfNeeded() {
        while (usage_bytes_ > capacity_bytes_ && !lru_.empty()) {
            usage_bytes_ -= (64 + lru_.back().first.size() + lru_.back().second.size());
            index_.erase(lru_.back().first);
            lru_.pop_back();
        }
    }
};
```

#### 10. `SSTableBuilder` / `SSTableReader`（`RaftKV/include/raftkv/storage/sstable.h`）
- 磁盘布局：`[Data Blocks (4KiB, 前缀压缩 + 8B{size,CRC32})]* | Bloom Block | Index Block | 48B Footer (magic=0x3154535353564B52ULL)`。读端用无状态 `::pread()` + `LRUCache`，多线程安全。
```cpp
struct BlockHandle { uint64_t offset = 0; uint64_t size = 0; };
struct Footer {
    BlockHandle bloom_handle; // 布隆过滤器位置
    BlockHandle index_handle; // 索引块位置
    uint64_t magic = 0x3154535353564B52ULL; // "RKVSST1"
};
// Data Block 内条目：[shared_len | unshared_len | val_len | key_suffix | value]
// 读路径：BinarySearch(index_block) → bloom.MayContain(k) → cache.Get() 或 ::pread(fd, ...)
```

#### 11. `MergingIterator`（`RaftKV/include/raftkv/storage/merging_iterator.h`）
- 用 `std::push_heap`/`pop_heap` 维护多个 `StorageIterator*` 的小根堆，流式归并 Active/Immutable MemTable + L0~L3 SSTable，按 `user_key` 去重并按 `DeletionOutputPolicy` 过滤墓碑。
```cpp
class MergingIterator : public StorageIterator {
    std::vector<StorageIterator*> heap_; // HeapGreater 构成小根堆，堆顶=最小 InternalKey
    void AdvanceToNextUniqueKey() {
        while (!heap_.empty()) {
            StorageIterator* top = heap_.front();
            std::pop_heap(heap_.begin(), heap_.end(), HeapGreater{});
            heap_.pop_back();
            std::string cur_user_key = top->key().user_key;
            top->Next();
            if (top->Valid()) { heap_.push_back(top); std::push_heap(heap_.begin(), heap_.end(), HeapGreater{}); }
            if (cur_user_key != last_user_key_) { last_user_key_ = cur_user_key; return; }
        }
    }
};
```

#### 12. `Version` / `VersionEdit` / `VersionSet`（`RaftKV/include/raftkv/storage/version_set.h`）
- 不可变 `Version` 保存 `std::array<std::vector<FileMetaData>, 4>`（L0~L3），通过 `std::shared_ptr<const Version>` 做引用计数；Compaction 换版本时写 `MANIFEST` + 原子重命名 `CURRENT`，老读者手里快照绝不受干扰。
```cpp
struct Version {
    std::array<std::vector<FileMetaData>, 4> levels; // L0 允许重叠，L1~L3 严格有序不重叠
};
class VersionSet {
    std::mutex mu_;
    std::shared_ptr<const Version> current_; // 读者拷一份 shared_ptr 后释放锁即可无锁遍历
    void LogAndApply(const VersionEdit& edit) {
        auto next = BuildNextVersion(*current_, edit);
        AppendManifestAndFsync(edit); // 先落 MANIFEST
        current_ = std::move(next);   // 再原子切换当前版本
    }
};
```

#### 13. `RaftLog`（`RaftKV/include/raftkv/raft/raft_log.h`）
- 64MiB 分段日志文件 + 内存 `LogEntryRef{segment_id, offset, length, term}` 偏移索引 + `::pread()` 随机读 + 原子持久化 `hard_state{current_term, voted_for}`。避免把全量日志正文常驻内存。
```cpp
struct LogEntryRef { uint64_t segment_id; uint64_t offset; uint32_t length; uint64_t term; };
class RaftLog {
    std::vector<LogEntryRef> index_; // 只存偏移元数据，不常驻正文
    int active_fd_;                  // 当前 64MiB 活跃段
    Status Append(const LogEntry& e) {
        WriteFrame(active_fd_, e); ::fsync(active_fd_);
        index_.push_back({seg_id_, off, len, e.term});
    }
    Status ReadAt(uint64_t log_idx, LogEntry* out) const {
        const auto& r = index_[log_idx - base_index_];
        return PreadFrame(GetSegFd(r.segment_id), r.offset, r.length, out);
    }
};
```

#### 14. `FrameCodec` / `RpcFrame`（`RaftKV/include/raftkv/rpc/frame_codec.h`）
- 20B 大端固定包头：`magic=0x524B ("RK") | version=1 | msg_type | method_id | request_id | payload_size (<=16MiB)` + Protobuf 载荷 + 4B CRC32。半包返回 `kIncomplete` 不吞字节。
```cpp
struct RpcFrame {
    uint16_t magic = 0x524B;  // "RK"
    uint8_t  version = 1, msg_type = 0;
    uint32_t method_id = 0;
    uint64_t request_id = 0;  // 单连接并发多路复用匹配键
    uint32_t payload_size = 0; // <= 16 MiB
    // 后跟 payload_size 字节 Protobuf + 4B CRC32
};
```

#### 15. `SessionTable`（`RaftKV/include/raftkv/server/session_table.h`）
- `std::unordered_map<uint64_t, uint64_t>`（`client_id -> last_seq_num`），原子 temp+rename 落盘（magic `"RFTSESS1"` + CRC32），保障写幂等。
```cpp
class SessionTable {
    std::unordered_map<uint64_t, uint64_t> last_seq_; // client_id -> 已应用的最高 seq_num
public:
    bool ShouldApply(uint64_t client_id, uint64_t seq) const {
        auto it = last_seq_.find(client_id);
        return it == last_seq_.end() || seq > it->second; // 旧/重复 seq 直接跳过
    }
    void RecordApplied(uint64_t client_id, uint64_t seq) { last_seq_[client_id] = seq; }
};
```

---

### 二、`RaftPD`（3 个核心自定义结构）

#### 16. `RoutingTable` + `EndKeyLess`（`RaftPD/include/raftpd/metadata/routing_table.h`）
```cpp
// 约定：空字符串 "" 代表正无穷 (+∞)
struct EndKeyLess {
    bool operator()(const std::string& a, const std::string& b) const {
        if (a.empty()) return false;
        if (b.empty()) return true;
        return a < b;
    }
};
// std::map<std::string, uint64_t, EndKeyLess> by_end_key_;
// LocateKey(k)：upper_bound(k) 直接命中覆盖 k 的唯一 [start_key, end_key) Region！
```

#### 17. `TsoAllocator`（位打包原子发号，`RaftPD/src/tso/tso_allocator.cc`）
```cpp
// 单个 atomic<uint64_t> = [ 46-bit 物理毫秒 | 18-bit 逻辑序号 (0..262143) ]
uint64_t Allocate() {
    uint64_t cur = state_.load(relaxed);
    for (;;) {
        uint64_t phys = cur >> 18, log = cur & 0x3FFFF;
        uint64_t next = (now_ms > phys) ? (now_ms << 18) : ((phys << 18) | (log + 1));
        if (next > leased_limit_) return kNeedRenew; // 绝不越过已持久化租约上限！
        if (state_.compare_exchange_weak(cur, next, acq_rel)) return next;
    }
}
```

#### 18. `IdAllocator`（双检批量 CAS，`RaftPD/src/metadata/id_allocator.cc`）
- 平时直接 CAS 推进 `next_id_`（1 次 Raft 写管 1000 个 ID）；仅当 `next_id_ >= end_id_` 时加 `refill_mutex_` 清零 `next_id_` 并向 Raft 申请下一批 1000 个。
```cpp
uint64_t AllocateRange(uint64_t count) {
    for (;;) {
        uint64_t cur = next_id_.load(acquire), end = end_id_.load(acquire);
        if (cur != 0 && cur + count <= end) {
            if (next_id_.compare_exchange_weak(cur, cur + count, acq_rel)) return cur;
            continue;
        }
        std::lock_guard lk(refill_mutex_);
        next_id_.store(0, release);                 // 防止并发读者看到新旧混合视图
        auto [base, limit] = RaftAllocBatch(1000);  // 1 次 Raft 共识领 1000 个
        end_id_.store(limit, release);
        next_id_.store(base, release);
    }
}
```

---

### 三、`RaftProxy`（8 个数据结构）

#### 19. `StatusOr<T>`（`RaftProxy/include/raftproxy/common/status_or.h`）
- C++20 没有 `std::expected`，用 `std::variant<T, raftkv::Status>` 封装，构造期断言错误状态绝不能是 `OK`，避免抛异常。
```cpp
template <typename T>
class StatusOr {
    static_assert(!std::is_reference_v<T>);
    std::variant<T, raftkv::Status> storage_;
public:
    bool ok() const noexcept { return std::holds_alternative<T>(storage_); }
    const T& value() const & { return std::get<T>(storage_); }
    const raftkv::Status& status() const & { return std::get<raftkv::Status>(storage_); }
};
```

#### 20. `Task<T>` / `Task<void>` + `TaskDispatchQueue`（`RaftProxy/include/raftproxy/coro/task.h`）
```cpp
// 解决痛点：ASan/TSan 禁用尾调用优化时，对称转移连续 co_await 会爆调用栈！
inline thread_local std::vector<std::coroutine_handle<>>* current_dispatch_queue = nullptr;
// Resume 时把下一个待恢复句柄推进 thread_local 队列，由最外层 while 循环迭代弹出执行（Trampoline）。
```

#### 21. `WhenAllState<T>`（`RaftProxy/include/raftproxy/coro/when_all.h`）
- 保存 `std::atomic<size_t> remaining_`、保序 `vector<optional<T>> values_`、`vector<exception_ptr> errors_` 和父协程 `continuation_`；最后一个完成的子协程（`fetch_sub == 1`）负责唤醒父协程。
```cpp
template <typename T>
struct WhenAllState {
    std::atomic<std::size_t> remaining;
    std::vector<std::optional<T>> values; // 按输入下标存放，保序！
    std::vector<std::exception_ptr> errors;
    std::coroutine_handle<> continuation;
    void OnChildDone() {
        if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
            continuation.resume(); // 最后一个完成者唤醒父协程
    }
};
```

#### 22. `RegionCache`（`EndKeyLess` 透明比较 + `Flight` 单飞，`RaftProxy/src/route/region_cache.cc`）
```cpp
struct EndKeyLess {
    using is_transparent = void; // 允许直接传 string_view 查询零堆分配！
    bool operator()(std::string_view a, std::string_view b) const { ... }
};
// Singleflight：缓存失效时，第 1 个请求创建 Flight{active=true} 去问 RaftPD，
// 其余 999 个并发请求挂进 Flight::waiters 原地 co_await 同一个结果！
```

#### 23. `TokenBucketRateLimiter`（`RaftProxy/src/server/rate_limiter.h`）
- 浮点 `double tokens_` 配合 `std::mutex` 与 `steady_clock` 惰性补充（全局 QPS 限流，默认 10 万/s）。
```cpp
bool Allow(double cost = 1.0) {
    std::lock_guard lk(mu_);
    double elapsed_s = DurationSec(steady_clock::now() - last_refill_);
    tokens_ = std::min(capacity_, tokens_ + elapsed_s * refill_per_sec_);
    last_refill_ = steady_clock::now();
    if (tokens_ < cost) return false;
    tokens_ -= cost;
    return true;
}
```

#### 24. `CircuitBreaker`（`RaftProxy/include/raftproxy/storage_client/circuit_breaker.h`）
- 三态 FSM：`kClosed` →（连续失败 5 次）→ `kOpen`（拒绝 1s）→ `kHalfOpen`（放 1 个探测请求，成功回 `kClosed`，失败回 `kOpen`）。
```cpp
enum class State { kClosed, kOpen, kHalfOpen };
bool AllowRequest() {
    if (state_ == State::kClosed) return true;
    if (state_ == State::kOpen && now() >= open_until_) {
        state_ = State::kHalfOpen; half_open_in_flight_ = true; return true; // 放 1 个探针
    }
    return false;
}
```

#### 25. `MvccCodec`（`RaftProxy/src/txn/mvcc_codec.cc`）
- 编码三键空间：`L_<key>`、`D_<key>_<~start_ts>`、`W_<key>_<~commit_ts>`。核心技巧：`UINT64_MAX - ts` 大端存储，让 LSM 正向扫描最先看到最新版本。
```cpp
std::string EncodeDataKey(std::string_view user_key, uint64_t start_ts) {
    std::string out = "D_"; out.append(user_key); out.push_back('_');
    AppendBigEndian64(out, std::numeric_limits<uint64_t>::max() - start_ts); // 按位取反！
    return out;
}
```

#### 26. `RespParser`（显式栈解析器，`RaftProxy/src/protocol/resp_parser.cc`）
- 维护 `std::vector<ArrayFrame>` 栈代替递归函数，搭配 `std::from_chars` 解析整数，防超深嵌套攻击（限深 128）。
```cpp
struct ArrayFrame { std::size_t expected; std::vector<RespValue> elems; };
std::vector<ArrayFrame> stack_; // 显式栈取代函数递归，遇到 "*3\r\n" 入栈，集齐 3 个元素出栈
// 整数解析：std::from_chars(begin, end, val) —— 无 locale、无堆分配、不抛异常
```

---

### 四、`gateway`（3 个核心自定义结构）

#### 27. `FrameHeaderWire` + 14 个 `*Wire` 结构体（`gateway/include/gateway/protocol/*.h`）
- `#pragma pack(push, 1)` 固定大端二进制结构体，编译期 `static_assert` 锁死 `sizeof`/`alignof==1`/`offsetof`。例如 `FrameHeaderWire` = 24B（`magic`/`version`/`type`/`seq`/`payload_len`/`crc32`）。
```cpp
#pragma pack(push, 1)
struct FrameHeaderWire {
    uint16_t magic;       // 订单 0x4F52("OR") / 行情 0x4D44("MD")
    uint8_t  version, msg_type;
    uint32_t payload_len;
    uint64_t seq_num;
    uint32_t flags, crc32;
};
#pragma pack(pop)
static_assert(sizeof(FrameHeaderWire) == 24 && alignof(FrameHeaderWire) == 1);
```

#### 28. `EncodedFrame`（`gateway/include/gateway/protocol/wire_frame.h`）
- 栈上 `std::array<std::byte, 128>` + `size`，`view()` 返回 `std::span<const std::byte>`，零堆分配发包。
```cpp
struct EncodedFrame {
    std::array<std::byte, 128> bytes{};
    std::size_t size = 0;
    std::span<const std::byte> view() const noexcept { return {bytes.data(), size}; }
};
```

#### 29. `TokenBucketRateLimiter`（整数纳令牌版，`gateway/include/gateway/order/rate_limiter.h`）
```cpp
// 1 token = 1'000'000'000ULL nanotokens（零浮点误差！）
uint64_t elapsed_ns = now_ns - last_refill_ns_;
if (refill_per_sec_ <= (max_nanotokens_ - tokens_) / elapsed_ns) // 防乘法溢出！
    tokens_ += elapsed_ns * refill_per_sec_;
else
    tokens_ = max_nanotokens_;
```

---

### 五、`PretradeRisk`（3 个核心自定义结构）

#### 30. `DoubleBuffer<T>`（`PretradeRisk/include/riskgate/common/double_buffer.h` & `FeedHub/.../double_buffer.h`）
```cpp
struct alignas(64) Slot {
    alignas(64) std::atomic<uint32_t> readers{0};
    alignas(64) T value{};
};
Slot slots_[2];
alignas(64) std::atomic<uint32_t> active_{0};
alignas(64) std::atomic_flag writer_gate_ = ATOMIC_FLAG_INIT;

ReadGuard AcquireRead() {
    for (;;) {
        uint32_t idx = active_.load(acquire);
        slots_[idx].readers.fetch_add(1, acquire);
        if (active_.load(acquire) == idx) return ReadGuard{&slots_[idx]}; // 双检确认没翻槽
        slots_[idx].readers.fetch_sub(1, release);
    }
}
```

#### 31. `SlidingWindowCounter`（`PretradeRisk/include/riskgate/common/sliding_window.h`）
- 1ms 粒度环形桶 `std::vector<Bucket{epoch_ms, count, valid}>`（默认 1000 桶）。当前 `Count()` 线性扫全桶（改进点：维护滚动总和做到 O(1)）。
```cpp
struct Bucket { int64_t epoch_ms = 0; uint64_t count = 0; bool valid = false; };
void Record(int64_t now_ms) {
    auto& b = buckets_[now_ms % bucket_count_];
    if (!b.valid || b.epoch_ms != now_ms) { b = {now_ms, 1, true}; }
    else { ++b.count; }
}
```

#### 32. `RiskPipeline<Rules...>`（`PretradeRisk/include/riskgate/rules/pipeline.h`）
- 编译期 `std::tuple<Rules...>` + `std::apply` + C++17 短路折叠表达式 `(rule.Check(...) && ...)`，消灭虚函数表跳转。
```cpp
template <typename Context, RiskRule<Context>... Rules>
class RiskPipeline {
    std::tuple<Rules...> rules_;
public:
    bool Evaluate(const RiskOrderRequest& req, Context& ctx, const RiskConfig& cfg, RiskDecision& out) const {
        return std::apply([&](const auto&... r) { return (r.Check(req, ctx, cfg, out) && ...); }, rules_);
    }
};
```

---

### 六、`MatchEngine`（9 个硬核自定义结构）

#### 33. `SpscRingBuffer<T, Cap>`（`MatchEngine/include/matchcore/common/spsc_queue.h`）
- `alignas(64)` 隔离写端（`tail_` + `producer_cached_head_`）与读端（`head_` + `consumer_cached_tail_`），2 的幂位掩码寻址，`std::construct_at`/`destroy_at`/`launder`。只有本地缓存判满/判空时才读对端原子变量，极大降低缓存行弹跳。
```cpp
alignas(64) std::atomic<std::size_t> tail_{0}; std::size_t producer_cached_head_{0};
alignas(64) std::atomic<std::size_t> head_{0}; std::size_t consumer_cached_tail_{0};
alignas(alignof(T)) std::array<std::byte, Cap * sizeof(T)> storage_;
// Push 快路径：if (next == producer_cached_head_) producer_cached_head_ = head_.load(acquire);
//            construct_at(slot, std::move(v)); tail_.store(next, release);
```

#### 34. `MpscQueue<T, Cap>`（Vyukov 无锁版，`MatchEngine/include/matchcore/common/mpsc_queue.h`）
- 每个 `Cell` 独占 `alignas(64)`，自带 `std::atomic<size_t> sequence`。生产者 CAS 抢 `enqueue_pos_` 后写入并将 `sequence = pos + 1`；消费者检查 `sequence == pos + 1` 出队后将 `sequence = pos + Cap`。
```cpp
struct alignas(64) Cell { std::atomic<std::size_t> seq; alignas(alignof(T)) std::byte data[sizeof(T)]; };
// Push: pos = enqueue_pos_.load(); diff = cell.seq - pos;
//       if (diff == 0 && enqueue_pos_.compare_exchange_weak(pos, pos+1)) { write; cell.seq.store(pos+1, release); }
// Pop:  if (cell.seq == pos+1) { read; cell.seq.store(pos+Cap, release); }
```

#### 35. `OrderNode`（`MatchEngine/include/matchcore/book/order_node.h`）
- 侵入式双向链表节点，自带 `prev`、`next` 和 `PriceLevel* level` 回指指针，摘插 O(1) 且零额外外壳节点分配。
```cpp
struct OrderNode {
    OrderId order_id; AccountId account_id; Price price; Qty leaves_qty; Side side; SeqNum seq_num;
    OrderNode* prev = nullptr;
    OrderNode* next = nullptr;
    PriceLevel* level = nullptr; // 回指所属价格档位
};
```

#### 36. `OrderPool<T, Cap>`（`MatchEngine/include/matchcore/book/pmr_pool.h`）
```cpp
alignas(64) std::array<std::byte, kBufferSize> buffer_;
std::pmr::monotonic_buffer_resource mono_{buffer_.data(), buffer_.size(), std::pmr::null_memory_resource()};
std::pmr::unsynchronized_pool_resource pool_{&mono_}; // 严禁回退堆分配！
FreeNode* free_head_ = nullptr; // 侵入式单向空闲链表，O(1) 申请归还
```

#### 37. `PriceLevel`（`MatchEngine/include/matchcore/book/price_level.h`）
- 基于 `OrderNode` 的 FIFO 侵入式双向链表，同步维护 `total_qty` 与 `order_count` 聚合值，支撑 O(1) L2 档位查询。
```cpp
struct PriceLevel {
    Price price = 0; Qty total_qty = 0; std::size_t order_count = 0;
    OrderNode *head = nullptr, *tail = nullptr;
    void PushBack(OrderNode* n) {
        n->prev = tail; n->next = nullptr; n->level = this;
        (tail ? tail->next : head) = n; tail = n;
        total_qty += n->leaves_qty; ++order_count;
    }
};
```

#### 38. `PriceLevelTable<Cap, Compare>`（`MatchEngine/include/matchcore/book/price_level_table.h`）
- 分离固定槽位数组 `slots_`（保证 `OrderNode::level` 指针永不失效）与紧凑有序下标数组 `ordered_`（连续内存二分查找 `LowerBound`）+ 空闲栈 `free_slots_`。
```cpp
std::unique_ptr<PriceLevel[]> slots_;   // 永不搬家，指针稳定！
std::unique_ptr<uint32_t[]> ordered_;   // 有序下标数组，二分查找高缓存命中
std::unique_ptr<uint32_t[]> free_slots_;
```

#### 39. `FlatOrderIndex<Cap>`（`MatchEngine/include/matchcore/book/flat_order_index.h`）
- 开放寻址线性探测哈希表（负载因子 ≤ 50%），**斐波那契乘法哈希** `(key * 11400714819323198485ULL) >> kBucketShift`，**后移删除（无墓碑）**。
- **双位图 COW 快照**：`BeginSnapshot()` 仅拷贝 `snapshot_bits_ = active_bits_`；订单修改前懒保存副本 `PreserveBeforeMutation()`；导出时用 `std::countr_zero(w)`（硬件 TZCNT 指令）高速扫描置位订单。
```cpp
std::size_t BucketOf(OrderId id) const { return (id * 11400714819323198485ULL) >> kBucketShift; }
void BeginSnapshot() { snapshot_bits_ = active_bits_; snapshot_active_ = true; } // O(1) 拍快照
std::size_t NextSnapshotIdx(std::size_t word_i) {
    uint64_t w = snapshot_bits_[word_i];
    if (!w) return kInvalid;
    unsigned bit = std::countr_zero(w); // CPU 单条 TZCNT/BSF 指令
    snapshot_bits_[word_i] &= (w - 1);
    return word_i * 64 + bit;
}
```

#### 40. `SequencerInputQueue`（`MatchEngine/include/matchcore/engine/sequencer.h`）
- 包裹 `MpscQueue`，统一接收订单与控制命令。`SequencerInput` 和 `SequencedCommand` 均锁死 `sizeof==192, alignof==64, is_trivially_copyable_v`。
```cpp
struct alignas(64) SequencedCommand {
    SeqNum seq_num;
    CommandVariant payload; // OrderCommand | SessionTransition | CallAuctionCmd
};
static_assert(sizeof(SequencedCommand) == 192 && alignof(SequencedCommand) == 64);
static_assert(std::is_trivially_copyable_v<SequencedCommand>);
```

#### 41. `StandbyEgressGate`（`MatchEngine/include/matchcore/ha/standby_runner.h`）
- 纯原子状态门（`last_applied_seq_`、`takeover_start_seq_`、`active_epoch_`）。非主时静默吞掉输出（`Silent Egress`），升主瞬间打上递增 `term_epoch`。
```cpp
bool ShouldEmit(SeqNum seq, uint64_t& out_epoch) {
    last_applied_seq_.store(seq, release);
    if (!is_leader_.load(acquire) || seq < takeover_start_seq_.load(acquire)) return false; // Silent Egress
    out_epoch = active_epoch_.load(acquire); // 打上围栏令牌
    return true;
}
```

---

### 七、`FeedHub`（3 个新增核心自定义结构）

#### 42. `BroadcastRingBuffer<T, Cap>`（Seqlock 覆写广播环，`FeedHub/include/feedhub/bus/broadcast_ring_buffer.h`）
```cpp
struct Slot {
    std::atomic<uint64_t> version{0}; // 奇数=写中，偶数=可读
    std::array<std::atomic<uint64_t>, kWordCount> words; // 按 8B 原子分片读写防撕裂 UB
};
// 写端永不阻塞；慢消费者比对读前后 version 或发现落后 >= Cap 时返回 kOverrun！
```

#### 43. `RawTickWire`（`FeedHub/include/feedhub/protocol/wire_format.h`）
- `#pragma pack(1)` 40 字节大端线协议（magic `0x4648`），`static_assert` 锁死尺寸、对齐和每个字段偏移。
```cpp
#pragma pack(push, 1)
struct RawTickWire {
    uint16_t magic;       // 0x4648 ("FH")
    uint8_t  type, side;  // kAdd/kModify/kCancel/kTrade
    uint32_t symbol_id;
    uint64_t seq_num, ts_ns;
    int64_t  price, qty;
};
#pragma pack(pop)
static_assert(sizeof(RawTickWire) == 40 && alignof(RawTickWire) == 1);
```

#### 44. `ClosedBarBatch`（`FeedHub/include/feedhub/aggregator/bar_aggregator.h`）
- 栈上 `std::array<OhlcvBar, 4>` + `count`，K 线闭合零 `std::vector` 分配。
```cpp
struct ClosedBarBatch {
    std::array<OhlcvBar, 4> bars{}; // 最多同时闭合 1s/1m/5m/1d 四个周期
    std::size_t count = 0;
};
```

---

### 八、`OmsLedger`（6 个核心自定义结构）

#### 45. `RiskSubmitCallback`（`OmsLedger/include/omsledger/coro/risk_awaiter.h`）
- 32B `alignas(std::max_align_t) std::array<std::byte, 32>` 栈内小缓冲（SBO）+ 函数指针。用 C++20 `requires` 强迫闭包满足平凡拷贝/析构且 ≤ 32B，零堆分配替代 `std::function`。
```cpp
class RiskSubmitCallback {
    alignas(std::max_align_t) std::array<std::byte, 32> storage_{};
    void (*invoke_)(const std::byte*, const RiskOrderRequest&) = nullptr;
public:
    template <typename F>
        requires(sizeof(F) <= 32 && std::is_trivially_copyable_v<F> && std::is_trivially_destructible_v<F>)
    RiskSubmitCallback(F f) {
        std::construct_at(reinterpret_cast<F*>(storage_.data()), f);
        invoke_ = [](const std::byte* s, const RiskOrderRequest& r) { (*std::launder(reinterpret_cast<const F*>(s)))(r); };
    }
};
```

#### 46. `CompletionQueue`（SPSC，`OmsLedger/src/coro/risk_awaiter.cc`）
- 2 的幂原始字节环，`tail_+producer_cached_head_` 与 `head_+consumer_cached_tail_` 各自独占 64B 缓存行，隔离风控回调线程与协程恢复线程。
```cpp
alignas(64) std::atomic<std::size_t> tail_{0}; std::size_t producer_cached_head_{0};
alignas(64) std::atomic<std::size_t> head_{0}; std::size_t consumer_cached_tail_{0};
// 风控回调线程 Push(CompletedEntry) → 协程调度线程 Pop() 后 resume()，避免重入与跨线程阻塞
```

#### 47. `PendingRiskTable::Impl`（`OmsLedger/src/coro/risk_awaiter.cc`）
```cpp
// 每个 64B 槽位把 60-bit generation 与 4-bit SlotState 打包进同一个 atomic<uint64_t> control！
static constexpr uint64_t PackControl(uint64_t gen, SlotState st) { return (gen << 4) | uint64_t(st); }
// 槽位复用时 gen++，彻底杜绝 ABA 迟到回调误唤醒新订单；home_guards_ 防止并发线性探测绕过查重。
```

#### 48. `ReportDispatcher::QueueCell`（`OmsLedger/include/omsledger/coro/report_dispatcher.h`）
- Vyukov 有界无锁 MPSC 环（每槽 `alignas(64)` + `sequence`），并针对容量=1 特化 3 状态原子路径。
```cpp
struct alignas(64) QueueCell {
    std::atomic<std::size_t> sequence{0};
    alignas(alignof(MatchEvent)) std::byte storage[sizeof(MatchEvent)];
};
// capacity == 1 特化：std::atomic<uint8_t> single_slot_state_{0}; // 0=空 1=写入中 2=可读
```

#### 49. `EpochFence`（`OmsLedger/include/omsledger/coro/epoch_fence.h`）
```cpp
bool Accept(uint64_t epoch) {
    uint64_t seen = max_seen_epoch_.load(acquire);
    while (epoch > seen) {
        if (max_seen_epoch_.compare_exchange_weak(seen, epoch, acq_rel, acquire)) return true;
    }
    return epoch >= seen; // 小于 max_seen_epoch 一律丢弃防脑裂！
}
```

#### 50. `OrderState`（`OmsLedger/include/omsledger/state/order_state.h`）
- 48 字节栈内和类型 `std::variant<StateCreated, StateWorking, StateFilled, StateCanceled, StateRejected>` + `overloaded` 访问器，替代继承与虚表。
```cpp
template <class... Ts> struct overloaded : Ts... { using Ts::operator()...; };
template <class... Ts> overloaded(Ts...) -> overloaded<Ts...>; // C++17 CTAD
using OrderState = std::variant<StateCreated, StateWorking, StateFilled, StateCanceled, StateRejected>;
static_assert(sizeof(OrderState) == 48);
```

---

### 九、`trading_common` / `event_bus` / `telemetry` / `bridge`（8 个核心自定义结构）

#### 51. `TraceAndOrderMeta` & 10 个零拷贝事件结构体（`trading_common/include/trading_common/{types,events}.h`）
- `TraceAndOrderMeta`(64B)、`OrderCommand`(128B)、`RiskOrderRequest`(192B)、`RiskDecision`(56B)、`TradeEvent`(192B)、`OrderAck/Canceled/RejectedEvent`(各 128B)、`L2LevelDelta`(32B)、`MatchEvent`(256B `variant`)、`MarketFeedFrame`(128B)、`SessionTransitionEvent`(128B)。全部 `static_assert(is_trivially_copyable_v)`。
```cpp
struct alignas(64) TraceAndOrderMeta {
    uint64_t seq_no, term_epoch;
    uint64_t ts_ingress_ns, ts_risk_ns, ts_match_ns, ts_egress_ns;
    uint8_t  event_type, session_phase, flags, reserved[13];
};
static_assert(sizeof(TraceAndOrderMeta) == 64 && std::is_trivially_copyable_v<TraceAndOrderMeta>);
```

#### 52. `SpinWait`（`trading_common/include/trading_common/spin_wait.h`）
- `kTiered`（先 64 次 `_mm_pause()`/ARM `yield`，再 `this_thread::yield()`）与 `kPinnedBusyWait`（绑核死等不让出 CPU）。
```cpp
void Wait() noexcept {
    if (policy_ == SpinWaitPolicy::kPinnedBusyWait || spins_++ < 64) CpuRelax(); // _mm_pause / yield
    else std::this_thread::yield();
}
```

#### 53. `InProcQueueAdapter<Queue>`（`trading_common/include/trading_common/inproc_channel_adapter.h`）
- 用 C++20 Concept + `if constexpr` + `consteval` noexcept 传播统一 `TryPush`/`Push`/`Publish` 与 `TryPop`。
```cpp
template <typename Queue>
class InProcQueueAdapter {
    Queue* q_;
public:
    template <typename T>
    bool TryPush(const T& v) noexcept(TryPushNoexcept<Queue, T>()) {
        if constexpr (HasTryPush<Queue, T>) return q_->TryPush(v);
        else if constexpr (HasPush<Queue, T>) return q_->Push(v);
        else return q_->Publish(v);
    }
};
```

#### 54. `ShmHeader` / `ShmSlot<Payload>` / `ShmJournalLayout`（`event_bus/include/event_bus/shm_layout.h`）
- `alignas(4096) ShmHeader`（`write_seq` 偏移 64，`active_epoch` 偏移 128 各自独占缓存行）；每槽第 0 行独占 `commit_seq`，第 1 行放 `Payload`。
```cpp
struct alignas(4096) ShmHeader {
    std::atomic<uint64_t> magic; uint32_t version, slot_size; uint64_t capacity;
    alignas(64) std::atomic<uint64_t> write_seq;    // offset 64
    alignas(64) std::atomic<uint64_t> active_epoch; // offset 128
};
template <typename Payload> struct ShmSlot {
    alignas(64) std::atomic<uint64_t> commit_seq;
    alignas(64) Payload data;
};
```

#### 55. `ShmJournal` / `ShmPublisher` / `ShmSubscriber`（`event_bus/include/event_bus/{shm_journal,shm_channel}.h`）
- POSIX `shm_open` + `mmap` 共享内存单写多读日志，读写载荷采用 `std::atomic_ref<uint64_t>` 分片 + `seq_cst` 双检防撕裂，重启扫描连续 `commit_seq` 自动恢复 `write_seq`。
```cpp
// 写端 Append：
slot.commit_seq.store(0, seq_cst);                          // 标记写入中
for (size_t i = 0; i < words; ++i)
    std::atomic_ref<uint64_t>(dst[i]).store(src[i], relaxed);
std::atomic_thread_fence(std::memory_order_seq_cst);
slot.commit_seq.store(seq, release);                        // 原子提交
header.write_seq.store(seq, release);
```

#### 56. `TscCalibration`（`telemetry/include/telemetry/clock.h`）
- 预校准 `cycles_per_second` 和 Q32 定点 `nanoseconds_per_cycle_q32`，热路径用 `__rdtsc()` + `unsigned __int128` 移位换算纳秒，零浮点、零 syscall。
```cpp
uint64_t NowNs(const TscCalibration& cal) noexcept {
    uint64_t delta_tsc = __rdtsc() - cal.anchor_tsc;
    uint64_t delta_ns = static_cast<uint64_t>((static_cast<unsigned __int128>(delta_tsc) * cal.ns_per_cycle_q32) >> 32);
    return cal.anchor_ns + delta_ns; // 全程无浮点、无系统调用！
}
```

#### 57. `HdrHistogram` & `LatencyHistogramSet`（`telemetry/include/telemetry/hdr_histogram.h`）
- 固定 `7,424` 桶（`256` 精确 ns 桶 + `56` 倍频程 × `128` 子桶），`std::bit_width(value)` O(1) 算桶号。恒定 ~58KB 内存，误差 < 0.8%。
```cpp
std::size_t BucketIndex(uint64_t ns) {
    if (ns < 256) return ns;
    unsigned exp = std::bit_width(ns) - 1;          // O(1) 找最高位（硬件指令）
    unsigned sub = (ns >> (exp - 7)) & 0x7Fu;       // 低 7 位分 128 个子桶
    return 256 + (exp - 8) * 128 + sub;
}
```

#### 58. `AtomicCounter` & 10s 无锁滑窗 `LatencyWindow`（`telemetry/include/telemetry/metrics_registry.h` & `.cc`）
- `AtomicCounter` 独占 `alignas(64)`。`LatencyWindow` 有 10 个 1s 切片 × 2048 原子桶，每个 `atomic<uint64_t>` 打包 `(epoch_low32 << 32) | count_low32`，跨秒时 CAS 惰性清零重置。
```cpp
struct alignas(64) AtomicCounter { std::atomic<uint64_t> value{0}; };
// LatencyWindow 记录：
uint64_t cur = bucket.load(relaxed);
for (;;) {
    uint64_t next = ((cur >> 32) == epoch_lo32) ? (cur + 1) : ((uint64_t(epoch_lo32) << 32) | 1);
    if (bucket.compare_exchange_weak(cur, next, relaxed)) break;
}
```

*(注：`bridge/` 还定义了 `FeedBus = BroadcastRingBuffer<MarketFeedFrame, 65536>` 和编译期 `TransportTraits`；`RaftKV/OmsLedger/FeedHub` 还包含各自定长魔数二进制编解码器 `OMSR`/`FHL2`/`FHBR`/`FHTK`/`FHCP`/`MCS1`/`MCO1`。)*

---

## 第二部分：现代 C++17/20 新特性与 Linux 底层原语真实代码例解

### 1. C++20 `concept` + `requires`：编译期接口约束取代虚函数
```cpp
// PretradeRisk/include/riskgate/rules/concepts.h
template <typename Rule, typename Context>
concept RiskRule = requires(const Rule& rule, const trading::RiskOrderRequest& req,
                            Context& ctx, const RiskConfig& cfg, trading::RiskDecision& out) {
    { rule.Check(req, ctx, cfg, out) } -> std::same_as<bool>;
};
// 用法：RiskPipeline<Context, CancelRatioRule, RateLimitRule, ...>
// std::apply + 短路折叠 (rule.Check(...) && ...) 直接展开成 6 条内联 if，零 vtable 跳转！
```

### 2. C++20 协程（`co_await` / `co_return` / `coroutine_handle`）
```cpp
// OmsLedger/src/coro/order_pipeline.cc：异步写得像同步一样直观
auto idem = co_await idempotency_.Resolve(req);
auto risk = co_await RiskAwaiter{risk_table_, req}; // 挂起协程不堵线程
if (!risk.passed) co_return MakeReject(risk.reason);
co_await working_store_.CommitWorking(req);
```
> 工程坑点：`RaftProxy/include/raftproxy/coro/task.h` 用 `thread_local` 蹦床队列避免 ASan/TSan 关闭尾调用优化时对称转移爆栈。

### 3. C++20 `std::bit_cast` & `std::endian`（`gateway/include/gateway/protocol/wire_frame.h`）
- 替代触发严格别名 UB 的 `reinterpret_cast`，先 `memcpy` 到栈数组再 `std::bit_cast<uint64_t>`，编译期优化成单条指令。
```cpp
uint64_t ReadU64BE(std::span<const std::byte> src) {
    std::array<std::byte, 8> tmp{};
    std::memcpy(tmp.data(), src.data(), 8);
    uint64_t v = std::bit_cast<uint64_t>(tmp);
    if constexpr (std::endian::native == std::endian::little) v = __builtin_bswap64(v);
    return v;
}
```

### 4. C++20 `std::atomic_ref`（`event_bus/include/event_bus/shm_channel.h`）
- 给 `mmap` 映射的裸共享内存字节临时赋予原子读写能力，无需在裸内存上构造 `std::atomic` 对象。
```cpp
uint64_t word = std::atomic_ref<const uint64_t>(*ptr).load(std::memory_order_relaxed);
```

### 5. C++20 `std::bit_width` & `std::countr_zero` (`<bit>`)
- `MatchEngine` 的 `flat_order_index.h` 用 `std::countr_zero`（单条 CPU `TZCNT`/`BSF` 指令）扫快照位图；`telemetry` 的 `hdr_histogram.cc` 用 `std::bit_width` O(1) 算对数桶。
```cpp
unsigned bit = std::countr_zero(snapshot_word); // 找最低位 1 的下标
unsigned exp = std::bit_width(latency_ns) - 1;  // 计算 floor(log2(latency_ns))
```

### 6. C++20 `std::jthread` + `std::stop_token` + `std::latch`
- `jthread` 析构自动通知停止并 `join()`，防止忘记 `join` 崩程序；`bridge/src/runtime/recovery_orchestrator.cc` 用 `std::latch(3)` 并行探活 `RaftPD`/`RaftKV`/`RaftProxy`。
```cpp
std::latch ready{3};
std::jthread t1([&] { pd_ok = ProbePd(); ready.count_down(); });
std::jthread t2([&] { kv_ok = ProbeKv(); ready.count_down(); });
std::jthread t3([&] { px_ok = ProbeProxy(); ready.count_down(); });
ready.wait(); // 等三个探活全部返回才继续决定是否开闸
```

### 7. C++20 `std::construct_at` / `std::destroy_at` / `std::launder`
- 在预先分配的原始 `std::byte[]` 字节槽位（`SpscRingBuffer`、`MpscQueue`、`OrderPool`、`RiskSubmitCallback`）上安全原地构造/析构对象。
```cpp
T* obj = std::construct_at(reinterpret_cast<T*>(slot_bytes), std::move(val)); // 代替 placement new
T* ptr = std::launder(reinterpret_cast<T*>(slot_bytes)); // 通知编译器此地址已有新生命周期对象
std::destroy_at(ptr);
```

### 8. C++17 `std::variant` + `std::visit` + `overloaded` + CTAD
- 全项目用栈内和类型替代继承多态：`OrderState`（48B）、`MatchEvent`（256B）、`RaftEvent`（14 种事件）、`StatusOr<T>`。
```cpp
std::visit(overloaded{
    [](const StateWorking& s) { /* 处理挂单 */ },
    [](const StateFilled& s)  { /* 处理全成 */ },
    [](const auto&)           { /* 其余状态 */ }
}, order_state); // 编译期检查是否遗漏分支！
```

### 9. C++17 透明比较器 `is_transparent = void`（`RaftProxy/src/route/region_cache.cc`）
- 让 `std::map<std::string, CachedRegion, EndKeyLess>::find(string_view)` **零堆分配**，不隐式构造临时 `std::string`。
```cpp
struct EndKeyLess {
    using is_transparent = void; // 开启异构查找
    bool operator()(std::string_view a, std::string_view b) const noexcept { return a < b; }
};
auto it = cache_.find(std::string_view("oms/ord/42")); // 不会触发 std::string 堆分配！
```

### 10. C++17 `std::from_chars` / `std::to_chars`
- 无 locale 开销、无堆分配、不抛异常的极速数字↔字符串转换（用于 `RespParser`、KV key 编码、`metrics_registry.cc`）。
```cpp
int64_t val = 0;
auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
if (ec == std::errc{}) { /* 解析成功，零异常零堆分配 */ }
```

### 11. 原子内存序大白话（“寄快递”口诀）
- `relaxed`：各干各的，只保单变量自身不撕裂（统计计数器）。
- `release`（写）：**封箱贴封条**——之前的全部写操作必须完成，才能改标志位。
- `acquire`（读）：**拆箱见全物**——看到封条就一定能看到封箱前的全部数据。
- `acq_rel`：同时兼具 `acquire` 和 `release`（如 CAS 抢锁/推进 `EpochFence`）。
- `seq_cst`：全局统一顺序（最重，仅 `event_bus` Seqlock 栅栏使用）。
```cpp
// 经典 Release-Acquire 配对（SPSC 队列 / SkipList / DoubleBuffer）
payload_ = 42;                                   // 1. 装货
ready_.store(true, std::memory_order_release);   // 2. 封箱贴封条
// --- 另一线程 ---
if (ready_.load(std::memory_order_acquire))      // 3. 看到封条（拆箱）
    assert(payload_ == 42);                      // 4. 100% 看到完整货物！
```

### 12. Linux / POSIX 系统调用清单（精确归属）
- **`RaftKV`**：`epoll_create1(EPOLL_CLOEXEC)` + `EPOLLET`、`eventfd`、`timerfd`、`::readv` 聚集读、`::pread` 无状态读、`::fsync`、`::link` 硬链接零拷贝快照。
- **`gateway`**：`epoll`、`eventfd`、`TCP_NODELAY`、`MSG_DONTWAIT | MSG_NOSIGNAL`、UDP 组播、`explicit_bzero` 抹密。
- **`event_bus`**：`shm_open`、`ftruncate`、`mmap(MAP_SHARED)`、`munmap`、`shm_unlink`。
- **`telemetry`**：`clock_gettime(CLOCK_MONOTONIC_RAW)`、`__get_cpuid`、`__rdtsc`、`pthread_setaffinity_np` 绑核、`mlockall(MCL_CURRENT | MCL_FUTURE)` 锁内存、`pthread_setschedparam(SCHED_FIFO)`、`setpriority(nice=19)`。
- **`trading_common`**：`_mm_pause()`（x86）/ `yield`（ARM）。
- **`bridge`**：`pthread_sigmask` + `sigwait` 优雅退出。
```cpp
// 示例：telemetry 绑核与锁内存（防止缺页中断和线程漂移造成尾延迟抖动）
cpu_set_t set; CPU_ZERO(&set); CPU_SET(core_id, &set);
pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
mlockall(MCL_CURRENT | MCL_FUTURE);
```
