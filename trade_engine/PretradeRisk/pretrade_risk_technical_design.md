# 基于编译期规则链与双缓冲无锁热更新的盘前风控网关技术设计文档（v2 架构对齐版）

## 1. 项目概述与设计目标

本项目旨在使用现代 C++（**C++20**）从零构建一个高可靠、低延迟的金融交易盘前风控与实时头寸预检网关（**Pre-Trade Risk Gateway**，下文简称 **RiskGate**）。

为彻底消除“多模块各自落盘导致的资金两本账与崩溃状态撕裂”，`RiskGate` 在全局架构中明确收口为**纯内存高频风控与实时预冻结网关**：
- **权威持久化账本归口 `OmsLedger`**，`RiskGate` 不直接向 `KV-store` 写账户余额/持仓（仅持久化风控全局配置 `rg/cfg/risk_rules`）；
- 启动时由联动层从 `OmsLedger` 权威账本一次性加载各账户初始资金、持仓及未决挂单冻结额度，重建内存 `AccountContext`；
- 运行期热路径按 `account_id` 分片串行执行编译期风控规则链与内存预冻结，同时完整支持**新单校验**与**撤单频率/撤单比统计**两条分支。

### 1.1 核心能力清单

- **全指令覆盖（新单 + 撤单）**：新单走完整风控流水线（速率限制 → 价格笼子 → 自成交防范 STP → 资金/持仓预冻结）；撤单走轻量级撤单比监控分支，不触发重复冻结。
- **市价单防穿仓预冻结**：限价买单按 `limit_price * qty + est_fee` 预冻结；市价买单强制按当日**涨停价（`upper_limit_price`）**预冻结，杜绝 `price == 0` 绕过余额检查。
- **价格改善（Price Improvement）精确解冻**：记录每笔订单的原始冻结单价 `orig_freeze_price`，当实际成交价优于委托价时，实时将差额 `(orig_freeze_price - exec_price) * qty` 退还至内存 `available_cash`。
- **双缓冲配置无锁热更新**：支持盘中动态更新涨跌停价、单笔限额与限流阈值，热路径读取零锁、零撕裂。
- **编译期静态规则链**：基于 C++20 `Concepts` 与模板折叠表达式静态编排风控
  规则，移除运行时规则注册；实际派发收益通过 F4.2 基准验证。
- **MatchCore Egress 回报适配**：实现 `MatchEventSink` 适配器，复制成交与订单事件，并将成交按 maker/taker 账户分别路由到对应 `RiskShard`。

### 1.2 核心技术选型总览

| 架构层次 | 核心技术方案 | 关键设计考量 |
| :--- | :--- | :--- |
| 开发语言与构建 | C++20 + CMake + GoogleTest + `trading_common` | 实战 `Concepts`、折叠表达式、`std::chrono`、`std::atomic` 内存序 |
| 规则引擎抽象 | C++20 `Concepts` + `RiskPipeline<Rules...>` | 编译期静态展开与短路求值，零虚函数表开销 |
| 配置热更新模型 | 双缓冲（`DoubleBuffer<RiskConfig>`）+ 读计数守卫 | 读多写少热路径完全无锁；配置变更持久化至 `rg/cfg/risk_rules` |
| 并发分片模型 | 按 `account_id % M` 分片（M 个 `RiskShard` 线程） | 保证同一账户跨多标的下单/成交/撤单的资金与 STP 校验严格串行 |
| 下游对接方式 | M 个 `RiskShard` 共同写入 `MatchCore` 的 MPSC 入口队列 | 彻底解决 `account_id` 分片与 `symbol_id` 分片的 M:N 并发对接 |
| 上游回报接入 | `MatchEventSink` 适配器 + 每 shard 有界队列 | Egress 单线程调用时复制并拆分 maker/taker 双边回报，队列满形成反压 |

---

## 2. 整体分层架构与数据流

### 2.1 系统分层架构

```text
+-------------------------------------------------------------------+
| 上游输入: OmsLedger (RiskOrderRequest + OrderFeeTerms) |
| & 撮合回报: MatchCore::Egress -> MatchCoreEventAdapter |
|   (MatchEvent: Trade / Cancel / Ack，按 account_id 拆入 RiskShard) |
+-------------------------------------------------------------------+
 | 按 account_id % M 路由至对应 RiskShard 的 MPSC 队列
 v
+-------------------------------------------------------------------+
| [Layer 1] 账户分片上下文 (RiskShard 0..M-1) |
| - 独占该分片内所有 AccountContext (Available/Frozen/Positions/STP)|
| - 维护订单冻结表 active_order_freeze_[order_id] (含 orig_price) |
+-------------------------------------------------------------------+
 |
+--> [分支 A: NewOrder] --> RiskPipeline<CancelRatio, Rate, PriceLimit,
|                                PriceCage, STP, Balance>
 |     ├─ 通过 -> 内存扣减可用/增加冻结 -> 回传 RiskDecision(Pass, req_id) 给 OmsLedger 落盘冻结后再入 MatchCore
 |     └─ 拒绝 -> 立即返回 RiskDecision(Rejected) 给 OmsLedger
 |
 +--> [分支 B: CancelOrder] -> CancelRatio -> RateAndCancelRatio 规则
 |     ├─ 通过 -> 回传 RiskDecision(Pass, req_id) 给 OmsLedger 转发 MatchCore
 |     └─ 拒绝 -> 返回 RiskDecision(CancelRatioExceeded) 给 OmsLedger
 |
 +--> [分支 C: MatchEvent (Trade / Canceled)] -> 按 orig_freeze_price
       精确解冻差额、更新内存持仓与 STP 活跃价位
```

### 2.2 为什么 `RiskGate` 不再独立写 KV 账户余额？

1. **避免两本账冲突**：权威资金与持仓仅由 `OmsLedger` 在 `RaftProxy` MVCC 事务中维护（`oms/acct/...`）。
2. **避免崩溃恢复撕裂**：热路径只做微秒级内存预检与冻结，无需等待异步 KV 落盘；进程重启时由联动层从 `OmsLedger` 权威账本 + 活跃订单表一次性灌入 `RiskGate` 内存，保证重启后 100% 与权威账本一致。

### 2.3 MatchCore Egress 回报适配器

`riskgate::MatchCoreEventAdapter` 实现 `matchcore::MatchEventSink`，由联动层注入 `EgressRouter`：

1. `PublishMatchEvent(const trading::MatchEvent&)` 在 Egress 单线程中同步调用，适配器必须在返回前复制事件到目标 `RiskShard` 队列。
2. `TradeEvent` 是双边回报：适配器分别按 `maker_account_id % M` 和 `taker_account_id % M` 投递一次，即使双方账户相同也不能省略任一角色。
3. `OrderAckEvent`、`OrderCanceledEvent` 和 `OrderRejectedEvent` 按 `account_id % M` 投递。
4. 任一目标队列满时必须阻塞反压，不得丢弃资金与持仓更新；所有适配器对象必须存活到 Egress 线程停止并汇合。

---

## 3. 核心 C++20 机制与风控逻辑设计

### 3.1 基于 `Concepts` 的编译期风控流水线

```cpp
namespace riskgate {

template <typename Rule, typename Context>
concept RiskRule = requires(const Rule& rule,
                            const trading::RiskOrderRequest& req,
                            Context& ctx,
                            const RiskConfig& cfg,
                            trading::RiskDecision& decision) {
  { rule.Check(req, ctx, cfg, decision) } -> std::same_as<bool>;
};

template <typename... Rules>
class RiskPipeline {
 public:
  explicit RiskPipeline(Rules... rules) : rules_(std::move(rules)...) {}

  template <typename Context>
    requires(RiskRule<Rules, Context> && ...)
  trading::RiskDecision Evaluate(const trading::RiskOrderRequest& req,
                                 Context& ctx,
                                 const RiskConfig& cfg) const {
    trading::RiskDecision res = MakePassDecision(req.command);
    if constexpr (sizeof...(Rules) > 0) {
      std::apply([&](const auto&... rule) {
        const bool all_passed =
            (rule.Check(req, ctx, cfg, res) && ...);
        static_cast<void>(all_passed);
      }, rules_);
    }
    return res;
  }

 private:
  std::tuple<Rules...> rules_;
};

} // namespace riskgate
```

- `Context` 保持模板化，F2.1 不提前依赖尚未实现的 `AccountContext`。
- `RiskOrderRequest` 将 OmsLedger 固化的 `OrderFeeTerms` 与原始
  `OrderCommand` 一起传给 RiskGate。
- 入口只调用一次 `MakePassDecision(cmd)`，将 `req_id`、订单号、账户、命令
  类型、风险价格和 `approved_qty` 写入唯一决策对象。
- 规则以 `RiskDecision&` 原地更新自己负责的字段；拒绝时调用
  `RejectInPlace(decision, reason)`，统一清除批准数量与冻结金额。
- 折叠表达式按模板参数从左到右求值。某一规则返回 `false` 后，后续规则不
  执行，流水线最终仍按值返回一份完整 `RiskDecision` 给 OmsLedger。
- 规则对象静态保存在 `std::tuple` 中，热路径不经过虚函数表。

### 3.2 关键边界规则修复

1. **市价单冻结定价**：
   - `OrderType::kLimit / kIOC / kFOK` 买单：`freeze_price = cmd.price`。
   - `OrderType::kMarket` 买单：`freeze_price = cfg.GetSymbolLimit(cmd.symbol_id).upper_limit_price`（从 A 股昨收价 + 涨停幅度加载），彻底堵死市价单 `price == 0` 穿仓漏洞。
2. **价格改善与差额退还**：
   - 冻结时记录 `OrderFreezeRecord{order_id, symbol_id, side, freeze_price, orig_qty, leaves_qty, fee_terms}`。
   - 收到双边 `trading::TradeEvent` 时，路由层将其分别投递给 `maker_account_id` 和 `taker_account_id` 所在的 `RiskShard`：
     - 买方按订单实际 maker/taker 角色选择费率，释放冻结并实扣
       `exec_price * trade_qty + actual_fee`，差额退回 `available_cash`，
       并增加对应 `symbol_id` 持仓。
     - 卖方按订单实际 maker/taker 角色选择费率，增加
       `available_cash += exec_price * trade_qty - actual_fee`。
3. **双缓冲配置持久化**：
   - `DoubleBuffer<RiskConfig>` 负责内存无锁切换；`ConfigKvStore` 将新 `RiskConfig` 写入 `KV-store` 唯一配置键 `rg/cfg/risk_rules`，成功后发布到内存，供重启时自动加载涨跌停和限流参数。

### 3.3 配置模型与无锁热更新细节

#### 3.3.1 `RiskConfig`

- `SymbolLimitConfig` 全量使用 `trading_common` 整数定点类型：
  - `prev_close_price`：A 股昨收价；
  - `upper_limit_price`、`lower_limit_price`：当日涨跌停价；
  - `tick_size`：最小变动价位，默认 `trading::kPriceTick`。
- `RiskConfig` 包含：
  - `version`：配置版本，由 `ConfigKvStore::Update` 每次递增；
  - `max_order_qty`、`max_order_notional`：单笔数量与名义金额上限；
  - `max_orders_per_sec`、`max_cancels_per_sec`：新单和撤单频率上限；
  - `max_cancel_ratio_bps`：撤单比上限，8000 表示 80.00%；
  - `min_cancel_ratio_samples`：启用撤单比判断前的最小样本数；
  - `price_cage_ratio_bps`：相对昨收价的对称价格笼子比例，默认 200 BPS；
  - `symbol_limits`：按 `symbol_id` 索引的标的配置。
- 所有价格、数量、金额和费率均使用整数；手续费率计算使用整数或
  `__int128` 中间值，禁止浮点数参与风控判断与持久化。
- 手续费率不属于全局风控配置，由 OmsLedger 在接单时固化并随
  `RiskOrderRequest` 传入；频率限制使用宽松正数，标的配置默认为空。未
  配置涨跌停价的标的由 `PriceLimitRule` Fail-Closed 拒绝。
- 配置不变量包括：价格和限额为正、跌停价不高于昨收价、涨停价不低于
  昨收价、tick size 为正、撤单比和价格笼子比例均不超过 10000 BPS。

#### 3.3.2 `DoubleBuffer<T>`

- 使用两个 64 字节缓存行对齐的槽位、原子活跃槽位索引和每槽读者计数。
- 读线程加载活跃槽位、增加读者计数并二次确认槽位；确认失败时回退重试。
  `ReadGuard` 析构时释放读者计数，热路径不使用互斥锁。
- 写线程使用 `atomic_flag` 串行化低频更新，选择非活跃槽并等待旧读者退出
  后覆盖，再以 release 语义发布新槽。已存在的 `ReadGuard` 始终读取完整
  旧配置。
- `RiskConfig::version` 与同批价格/阈值字段一起发布，用版本关联校验并发
  测试中的字段一致性。

#### 3.3.3 `ConfigKvStore`

- `RiskConfigKvClient` 是可注入的同步 KV 端口，提供单 Key `Get`/`Put`；
  生产环境可适配 RaftKV，单测使用内存实现。
- 固定配置键为 `rg/cfg/risk_rules`。
- 当前配置格式版本为 3，标量字段区包含全局价格笼子比例；版本 1 的全局
  费率字段及版本 2 的不完整字段布局均明确拒绝。
- 编码格式为小端：
  `[Magic:4B][FormatVersion:4B][ConfigVersion:8B][标量字段区]`
  `[SymbolCount:4B][按 SymbolId 升序的标的配置][CRC32:4B]`。
- 编码不得直接 `memcpy` 整个结构体；`unordered_map` 编码前按 SymbolId
  排序，保证同一配置产生确定载荷。
- 解码必须校验 magic、格式版本、总长度、CRC、SymbolId 严格升序以及配置
  不变量。
- `Update` 先递增版本并持久化，KV 成功后才发布内存配置；任一步失败保持
  旧配置。`Load` 仅在读取和解码成功后替换内存配置。

### 3.4 滑动时间窗计数器

- `SlidingWindowCounter` 使用 `std::chrono::steady_clock`，每个环形桶覆盖
  1ms，默认窗口为 1000ms。
- `Record(now)` 将事件计入 `now` 所在毫秒桶；`Count(now)` 汇总
  `[now - window + 1ms, now]` 内的有效桶。时间恰好达到窗口边界的旧事件
  不计入。
- 无时间参数的重载直接读取 `steady_clock::now()`；显式 `TimePoint` 重载
  供测试确定性推进时钟。
- 陈旧桶在计数时被忽略，环形槽复用时替换为新桶；环形桶不会无限增长。
- 该原语不内置同步，由同一 `RiskShard` 内的账户串行路径访问。下单和撤单
  分别使用独立实例，避免共享计数器引入额外竞争。

### 3.5 价格边界规则

- `PriceLimitRule` 以 `RiskConfig::symbol_limits` 为涨跌停硬边界来源，
  `prev_close_price`、`upper_limit_price`、`lower_limit_price` 和
  `tick_size` 均为整数定点数。
- `kLimit`、`kIOC`、`kFOK`：
  - `price > 0` 且 `price % tick_size == 0`；
  - `lower_limit_price <= price <= upper_limit_price`，边界值允许通过。
- `kMarket`：
  - 命令价格必须为 0；
  - 使用 `upper_limit_price` 填充 `RiskDecision.risk_price`，供资金冻结规则
    直接复用。
- 标的未出现在配置表中时 Fail-Closed，返回 `kPriceOutsideLimit`；非法价格
  或 tick 不对齐返回 `kInvalidOrder`。
- 撤单命令不进入价格笼子分支，直接返回通过结果。
- `PriceCageRule` 在涨跌停硬边界之后执行，读取同一标的的
  `prev_close_price` 与全局 `price_cage_ratio_bps`。限价类订单以
  `price * 10000` 精确比较
  `prev_close_price * (10000 ± price_cage_ratio_bps)`，上下边界均允许；
  市价单和撤单直接通过，缺标的或非法配置 Fail-Closed。

### 3.6 自成交防范规则

- `SelfTradePreventionState` 由账户上下文持有，按 `symbol_id` 维护活跃订单
  索引、买方价格降序价位表和卖方价格升序价位表。
- 订单只有通过全部风控并由 OMS 确认后才调用 `AddOrder()`，避免后续资金
  规则拒绝时污染 STP 状态。
- 成交回报调用 `UpdateLeaves()` 更新剩余量；剩余量归零时移除订单。撤单
  完成后调用 `RemoveOrder()`。
- `SelfTradePreventionRule` 从 Context 的 `self_trade_prevention` 成员读取
  账户级状态：
  - 限价类买单 `price >= lowest_sell` 时返回 `kSelfTrade`；
  - 限价类卖单 `price <= highest_buy` 时返回 `kSelfTrade`；
  - 市价买单存在任一活跃卖单、市价卖单存在任一活跃买单时拒绝。
- 撤单命令不进入自成交判断。状态对象不内置锁，由同一 `RiskShard` 内的
  账户串行路径访问。

### 3.7 速率限制与撤单比规则

- `RateLimitState` 由账户上下文持有，包含最近 1000ms 的新单计数器和撤单
  计数器。两个计数器均使用 `SlidingWindowCounter`。
- 风控检查只读取计数。订单独通过完整流水线并由 OMS 确认后，才调用
  `RecordOrder()` 或 `RecordCancel()`，避免后续规则拒绝污染状态。
- 新单分支在当前窗口计数达到 `max_orders_per_sec` 时拒绝。
- 撤单分支在当前撤单计数达到 `max_cancels_per_sec` 时拒绝。
- 计入本次待处理撤单后，样本数为
  `total = max(order_count, prospective_cancel_count)`。当
  `total >= min_cancel_ratio_samples` 且
  `prospective_cancel_count * 10000 > total * max_cancel_ratio_bps`
  时拒绝；恰好等于阈值允许。
- BPS 比较使用 `__int128` 中间乘法，禁止浮点数和 64 位乘法溢出。
- 热路径使用 `steady_clock::now()`；显式 `TimePoint` 接口用于确定性单测。
- `CancelRatioRule` 独立执行同一撤单比公式，只读账户
  `RateLimitState`，新单直接通过；通过时不写入 `RiskDecision`，拒绝时复用
  `RejectInPlace()`。`RiskShard` 将其放在规则链首位，使异常撤单在进入
  `RateLimitRule` 的频率及兼容性撤单比检查前短路。

### 3.8 资金与持仓预冻结规则

- `BalanceState` 由账户上下文持有，保存可用/冻结资金、逐标的可用/冻结
  持仓，以及 `order_id -> OrderFreezeRecord`。
- `OrderFreezeRecord` 保存订单号、标的、方向、原始冻结价、原始数量、剩余
  数量、由 OmsLedger 固化的 maker/taker 费率和预估手续费。
- 限价类买单冻结价为 `cmd.price`；市价买单冻结价为配置涨停价，禁止使用
  `price == 0` 绕过资金检查。
- 名义金额使用 `__int128` 计算 `price * qty`。买方角色尚未确定时，按
  maker/taker 两档费率中的较大值预估手续费并向上取整；冻结金额为名义
  金额加手续费，任一中间值超过 `int64_t` 上界时 Fail-Closed。
- 买单从可用资金转入冻结资金；卖单从可用持仓转入冻结持仓。
- 冻结成功时写入完整 `OrderFreezeRecord`，`RiskDecision` 返回冻结价和冻结
  金额。重复订单号、非法参数和缺失标的配置均拒绝。
- 本规则只执行冻结；成交、撤单和价格改善后的解冻由 F3.1 处理。

### 3.9 账户成交结算与撤单解冻

- `AccountContext` 保存账户号和 `BalanceState`，公开 `balance` 成员以接入
  编译期规则链；对象不内置锁，由所属 `RiskShard` 串行访问。
- 单笔 `TradeEvent` 包含 maker/taker 两个账户，调用
  `ApplyTrade(event, account_side)` 时显式指定当前账户的买方或卖方角色。
  同一账户的双边成交分别按买方订单和卖方订单结算，不因账户号相同而跳过。
- 买方成交按冻结记录的原冻结价和成交前后的剩余量计算本次释放金额，并
  按订单实际 maker/taker 角色选择费率计算手续费。释放额扣除成交金额和
  手续费后的差额退回可用资金；成交数量计入可用持仓。
- 原始 `TradeEvent` 只表达成交事实，不携带手续费；费率属于 OmsLedger
  固化的订单条款，MatchCore 与 Egress 不参与费率判断。
- 卖单成交从冻结持仓扣除成交数量，按订单实际 maker/taker 角色选择费率，
  净回款计入可用资金；卖单不回到可用持仓。卖出撤单则将撤销数量从冻结
  持仓退回可用持仓。
- `OrderCanceledEvent` 只能作用于账户号和订单号匹配的冻结记录，撤销数量
  不得超过当前剩余量。买入撤单释放对应冻结资金和预估手续费，剩余量归零
  后删除冻结记录。
- 成交回报的剩余量必须等于当前冻结剩余量减本次成交量，用于拒绝重复或
  乱序回报。所有事件先完成字段、状态和整数溢出校验，再一次性提交变更。

### 3.10 多分片线程与 MatchCore MPSC 对接

- `RiskGateway<M>` 按 `account_id % M` 将 `RiskOrderRequest` 写入固定分片
  的 `matchcore::MpscQueue` 入口；入口支持多个 OmsLedger 生产者并发提交。
- 每个 `RiskShard` 只有一个消费者线程，独占该分片内全部 `AccountContext`，
  从结构上保证同一账户的余额、持仓、限流和 STP 状态串行访问。
- 分片按 `RateLimitRule -> PriceLimitRule -> SelfTradePreventionRule ->
  BalanceRule` 执行规则链；完整通过后才记录限流和 STP 状态，避免拒绝订单
  污染账户状态。
- 决策写入多个分片共享的 MPSC 队列，保留 `req_id`。OmsLedger 的单消费者
  回调循环按 `req_id` 唤醒等待协程。
- OmsLedger 在冻结事务落盘成功后调用 `PublishToMatchCore()`，向 MatchCore
  的 MPSC 入口投递原始 `OrderCommand`。该类型不包含费率，确保 OmsLedger
  仍是唯一费率来源。
- 所有入口和结果队列均有界，满队列通过让出线程等待反压。停止时必须先
  停止请求生产者，`RiskGateway` 再请求分片停止并等待已入队请求及其决策
  排空。
- 未知账户返回 `kSystemUnavailable`；请求缺少 `req_id`、订单号、正数量或
  非法命令/方向时返回 `kInvalidOrder`。
- F3.2 只提供 Egress 回报接入所需的账户分片边界；`TradeEvent` 双边复制、
  maker/taker 路由和 `MatchEventSink` 实现由 F3.3 接入。

### 3.11 MatchCore Egress 回报适配

- `MatchCoreEventAdapter` 实现 `matchcore::MatchEventSink`。Egress 同步
  调用时，适配器先复制 `trading::MatchEvent`，再完成全部目标分片入队后
  返回。
- 双边成交按 maker 在前、taker 在后的顺序投递。maker 方向为 aggressor
  的对侧，taker 方向为 aggressor；同一账户双边成交仍投递两次，分别结算
  买方和卖方冻结记录。
- 单边订单事件按 `account_id % M` 路由到对应分片。`OrderCanceledEvent`
  由分片调用 `AccountContext::ApplyCanceled()` 解冻并同步 STP；
  `OrderAckEvent` 和 `OrderRejectedEvent` 当前只完成分片路由。
- `MatchEventRouter` 是适配器与 `RiskGateway` 的同步边界。分片入口有界，
  队列满时阻塞反压，不丢弃回报。
- 适配器使用原子会话计数记录发布事件数、成功投递数和失败数。所有适配器
  必须存活到 Egress 线程停止并汇合。

### 3.12 冷启动状态灌入

- `RiskGateway::LoadInitialState()` 接收 `AccountInitialState` 批次，仅允许在
  分片线程启动前调用。每个账户快照包含可用资金、冻结资金、逐标的持仓和
  活跃 `OrderFreezeRecord`。
- 快照中的可用资金与冻结资金分别表示当前可用额和已预冻结额，加载时直接
  还原，不再次执行预冻结；后续成交与撤单继续使用 F3.1 的结算路径。
- 活跃买单按原始冻结价、剩余数量和费率条款中的保守费率重算预估手续费与
  冻结额。单笔结果必须与记录的 `estimated_fee` 一致，所有买单冻结额之和
  必须等于账户冻结资金。
- 活跃卖单不冻结卖出所得手续费，`orig_freeze_price` 和 `estimated_fee`
  必须为 0；同一标的活跃卖单剩余量之和必须等于快照冻结持仓。
- 账户号、标的号和订单号必须唯一，资金与持仓非负，数量、费率及聚合值不得
  非法或溢出。整批快照先构造为独立 `AccountContext`，全部成功后才按
  `account_id % M` 写入分片，避免部分恢复。
- 冷启动不重建限流窗口和 STP 价位表；这两个运行期状态从服务恢复时刻重新
  统计，账户资金、持仓和订单剩余冻结以 OmsLedger 快照为准。

### 3.13 规则链派发性能基准

- `pipeline_bench` 使用四条轻量规则和 1,024 个请求，对比
  `RiskPipeline<Rules...>` 与 `unique_ptr<VirtualRiskRule>` 列表的决策延迟。
- 静态侧通过 `std::tuple` 展开具体规则；动态侧保持间接虚函数调用。基准
  目标使用 `-O3 -DNDEBUG` 并禁用去虚拟化，但不对静态规则启用特殊优化。
- 每种实现预热 100,000 次，随后执行 5 轮、每轮 10,000,000 次，报告耗时
  中位数和单次延迟。两种实现先验证通过/拒绝决策一致，再校验热循环校验和。
- 2026-12-09 初版在 QEMU x86_64 环境中，静态组合约 66.4 ns/op、虚函数
  列表约 14.0 ns/op，静态慢于虚函数基线。F2.1 将规则改为原地修改后，静态
  组合降至约 2.7 ns/op，比虚函数基线快约 5.2 倍；完整复测见
  `docs/benchmarks/20261215-f21-pipeline-inplace.md`。
- 基准数字受虚拟机和 CPU 调度影响，只作为同一环境的相对参考，不设置跨
  机器性能阈值。
- 优化前完整测试环境、原始输出和六次复跑记录见
  `docs/benchmarks/20261209-pipeline-dispatch.md`。

---

## 4. 工程目录结构与分阶段开发路线图

### 4.1 工程目录结构

```text
riskgate/
├── CMakeLists.txt           # 依赖 trading_common 与 MatchCore 接口
├── include/riskgate/
│   ├── common/              # double_buffer.h, sliding_window.h, risk_config.h
│   ├── rules/               # concepts.h, price_limit_rule.h, stp_rule.h, rate_limit_rule.h, balance_rule.h, pipeline.h
│   ├── account/             # account_context.h, risk_shard.h
│   └── gateway/             # risk_gateway.h, config_kv_store.h, matchcore_event_adapter.h
├── src/
└── tests/
    ├── unit/                # 新单/撤单双分支、市价单防穿仓、价格改善退差额、双缓冲 TSan 测试
    └── bench/               # RiskPipeline 编译期静态组合 vs 虚函数动态多态性能对比
```

### 4.2 分阶段开发路线图

| 阶段 | 里程碑名称 | 核心交付物 | 阶段验收标准 |
| :--- | :--- | :--- | :--- |
| M1 | 并发原语与双缓冲配置 | `DoubleBuffer<RiskConfig>`、环形时间桶 `SlidingWindow`、`rg/cfg/risk_rules` 加载器 | 4 读 1 写高并发配置切换 TSan 零告警 |
| M2 | `Concepts` 规则流水线 | `RiskPipeline`、价格笼子、STP 自成交、撤单比、限价/市价资金预冻结规则 | 覆盖新单 + 撤单 + 市价买单按涨停价冻结全部单测 |
| M3 | 多分片 `RiskShard` 与闭环 | `MatchCoreEventAdapter`、按 `account_id % M` 分片、`OrderFreezeRecord` 差额退还、双边 `TradeEvent` 路由 | Egress 回报零丢失且 maker/taker 均准确路由，联动 `MatchCore` 跑 10 万笔混合交易资金与持仓严格守恒 |
| M4 | 性能基准与重启加载接口 | `LoadInitialState(accounts, active_orders)` 恢复接口 + 静态/动态多态压测 | 验证重启重建内存头寸 100% 精确，输出两种规则派发方式的延迟对比报告 |
