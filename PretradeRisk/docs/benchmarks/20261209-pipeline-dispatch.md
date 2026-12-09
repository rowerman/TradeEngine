# 2026-12-09 RiskPipeline 规则派发对比测试

## 1. 测试目的

比较以下两种规则链实现在相同业务语义和相同请求序列下的单次校验延迟：

- 编译期静态组合：`riskgate::RiskPipeline<Rules...>`；
- 传统多态组合：基类指针列表逐条调用虚函数。

本实验关注规则派发和 `RiskDecision` 生成开销，不代表包含配置读取、限流、
STP 和资金冻结的完整生产规则链延迟。

## 2. 测试环境

| 项目 | 配置 |
| :--- | :--- |
| 日期 | 2026-12-09 |
| 操作系统 | Linux 6.8.0-151-generic x86_64 |
| CPU | QEMU Virtual CPU version 2.5+，16 vCPU |
| 编译器 | GCC 13.3.0 |
| C++ 标准 | C++20 |
| 构建目录 | `build` |
| 优化参数 | `-O3 -DNDEBUG` |
| 派发控制 | `-fno-devirtualize -fno-devirtualize-speculatively` |
| 严格告警 | `-Wall -Wextra -Wpedantic -Werror` |

完整编译参数：

```text
-g -std=c++20 -Wall -Wextra -Wpedantic -Werror
-O3 -DNDEBUG -fno-devirtualize -fno-devirtualize-speculatively
```

## 3. 被测实现

### 3.1 编译期静态组合

```cpp
using StaticPipeline =
    riskgate::RiskPipeline<RequestIdRule, SymbolRule,
                           PriceRule, QuantityRule>;
```

规则存放在 `std::tuple` 中，通过 `std::apply` 和折叠表达式按顺序展开。
任意规则拒绝后停止执行后续规则。

### 3.2 虚函数规则列表

每条规则由 `VirtualRuleAdapter<Rule>` 包装，基类接口为：

```cpp
virtual trading::RiskDecision Check(
    const trading::RiskOrderRequest& request,
    BenchContext& context,
    const riskgate::RiskConfig& config) const = 0;
```

规则对象由 `std::unique_ptr<VirtualRiskRule>` 持有，运行时逐条调用虚函数。
基准目标禁用去虚拟化，确保测量传统间接派发路径。

## 4. 规则和输入

四条规则与生产规则链解耦，只执行轻量字段判断：

| 规则 | 放行条件 | 拒绝原因 |
| :--- | :--- | :--- |
| `RequestIdRule` | `req_id != 0` | `kInvalidOrder` |
| `SymbolRule` | `symbol_id != 0` | `kInvalidOrder` |
| `PriceRule` | `0 < price <= 1,000,000` | `kPriceOutsideLimit` |
| `QuantityRule` | `0 < qty <= 1,000,000` | `kInvalidOrder` |

- 输入数组包含 1,024 个全部可放行的 `RiskOrderRequest`。
- 请求号、订单号和数组下标逐项变化，避免使用单一常量请求。
- 请求数组、规则对象和配置均在计时循环外构造。
- 正式测量循环内不写日志、不分配堆内存、不调用系统服务。

## 5. 正确性检查

正式计时前，两种实现分别处理以下五个场景并逐字段比较 `RiskDecision`：

1. 完整合法请求；
2. `req_id == 0`；
3. `symbol_id == 0`；
4. `price == 0`；
5. `qty == 0`。

比较字段包括请求号、订单号、账户号、风险价格、批准数量、命令类型、批准
状态和拒绝原因。任一结果不同，基准直接返回失败。

热循环还累计以下校验和，两种实现必须完全一致：

```text
checksum += decision.req_id
          + decision.approved_qty
          + static_cast<uint64_t>(decision.reject_reason)
```

## 6. 测量方法

- 每种实现先预热 100,000 次；
- 正式测量 5 轮，每轮 10,000,000 次；
- 每轮使用 `std::chrono::steady_clock` 记录起止时间；
- 每轮输出 `total_ns / 10,000,000` 作为该轮单次延迟；
- 5 轮单次延迟取中位数作为该次运行的最终结果；
- 最终报告中的静态/虚函数延迟比按“静态中位数 / 虚函数中位数”计算；
- 没有设置跨机器性能阈值，校验和不一致才视为失败。

## 7. 复现命令

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target pipeline_bench
./build/tests/pipeline_bench
```

## 8. 代表性原始输出

```text
RiskPipeline dispatch benchmark
iterations/round=10000000, rounds=5, warmup=100000, requests=1024
compile-time pipeline    median=66.464 ns/op, round=664.641 ms
virtual rule list        median=13.867 ns/op, round=138.666 ms
latency(static/virtual)=4.793x, latency(virtual/static)=0.209x, checksum=6124877120
```

## 9. 多次复跑

每行先由单次运行内部 5 轮取中位数，本节再对多次运行的中位数做汇总。

| 复跑 | RiskPipeline | 虚函数列表 | 静态/虚函数延迟比 |
| ---: | ---: | ---: | ---: |
| 1 | 66.339 ns/op | 13.787 ns/op | 4.812x |
| 2 | 66.275 ns/op | 13.795 ns/op | 4.804x |
| 3 | 64.884 ns/op | 15.993 ns/op | 4.057x |
| 4 | 66.674 ns/op | 14.064 ns/op | 4.741x |
| 5 | 67.975 ns/op | 14.128 ns/op | 4.811x |
| 6 | 66.464 ns/op | 13.867 ns/op | 4.793x |
| 本次复跑中位数 | 66.402 ns/op | 13.966 ns/op | 4.755x |

六次运行均得到相同校验和 `6124877120`。

## 10. 结果解读

- 在当前虚拟机、编译器和优化参数下，虚函数规则列表明显快于静态组合。
- 单次运行结果稳定在静态约 65-68 ns/op、虚函数约 14-16 ns/op。
- 结果不能直接外推到完整生产规则链。生产规则包含配置查询、时间窗口、
  价位结构和余额变更，其相对开销可能不同。
- 当前没有进行指令计数器或采样分析，不能把差异唯一归因于虚函数派发。
  静态展开后的代码体积、重复 `RiskDecision` 生成和多分支路径都可能是
  影响因素。
- 该实验说明“编译期静态组合一定更快”不能作为未经验证的结论。后续优化
  应以同一基准、相同环境和相同输入下的回归数据为依据。
