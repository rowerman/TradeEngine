# trading_common

`trading_common` 是 `TradeEngine` 下各交易子模块共同依赖的 C++20 纯头文件库。

## 职责

- 统一价格、数量、订单、成交、账户、标的和序列号类型。
- 统一买卖方向、订单类型、命令类型、交易时段和拒单原因编码。
- 提供无浮点误差的定点价格换算和按最小价位舍入。
- 提供 A 股 10% 和 20% 涨跌停价格计算。
- 提供订单、风控、成交、回执、L2 档位增量、行情帧和时段切换的公共事件契约。
- 提供固定的 64 字节 `TraceAndOrderMeta`，统一承载定序、任期、全链路时间戳和交易时段字段。
- 提供 `OrderInputChannel`、`EventOutputChannel` 传输 Concept 和非拥有型进程内队列适配器。
- 提供跨平台 CPU relax 和分级 `SpinWait`，支持非绑核分阶段退避及绑核纯忙等。
- 提供 A 股日线数据源端口和四位定点日线记录契约。

## 依赖关系

- 被 `FeedHub`、`MatchEngine`、`OmsLedger` 和 `PretradeRisk` 引用。
- 不依赖任何业务子模块或第三方运行库。

## 使用方式

在父工程的 `CMakeLists.txt` 中添加公共库：

```cmake
add_subdirectory(trading_common)
target_link_libraries(your_target PRIVATE trading_common::trading_common)
```

代码中通过公共 include 前缀引用：

```cpp
#include <trading_common/events.h>
#include <trading_common/channel_concepts.h>
#include <trading_common/fixed_point.h>
#include <trading_common/daily_bar_source.h>
#include <trading_common/inproc_channel_adapter.h>
#include <trading_common/spin_wait.h>
#include <trading_common/types.h>
```

## 修改约束

- 类型宽度、枚举值和价格缩放属于跨模块二进制契约，修改前必须评估所有子模块。
- 价格计算必须保持整数运算；`FromFixedPrice` 仅用于展示和测试。
- 日线查询日期为闭区间，数据源成功时必须返回按交易日升序的记录。
- 事件结构统一由 `events.h` 定义，业务子模块不得重复定义。
- 事件结构的大小、对齐和平凡可拷贝性质由 `static_assert` 锁定，字段布局变更必须同步全部子模块。
- `OrderCommand`、`MarketFeedFrame`、`SessionTransitionEvent` 和 `MatchEvent`
  的四个具体替代类型均携带 `meta`，核心契约按 64 字节对齐；`MatchEvent`
  仍保持 `std::variant` 接口。
- 当前锁定布局：`TraceAndOrderMeta` 为 64 字节，`OrderCommand`、
  `MarketFeedFrame` 与 `SessionTransitionEvent` 为 128 字节，`MatchEvent`
  为 256 字节。
- 业务代码只依赖 `TryPop` / `TryPush` 通道语义；`InProcQueueAdapter` 按 `TryPush`、`Push`、`Publish` 的顺序适配底层队列，且不复制或不拥有队列。
- 单线程热路径默认使用 `SpinWaitPolicy::kTiered`：先执行 64 次 CPU relax，
  仍未推进时再让出线程；绑定独占 CPU 后可显式选择
  `SpinWaitPolicy::kPinnedBusyWait`，避免主动触发调度。
- 每次成功推进队列后必须调用 `SpinWait::Reset()`，下一次等待会重新从 CPU
  relax 阶段开始；`SpinWait` 只允许所属单线程访问。
