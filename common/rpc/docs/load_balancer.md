# LoadBalancer

`LoadBalancer` 为固定节点数的一组节点选择健康索引。健康掩码使用
`std::vector<bool>`；节点数由构造参数给出，掩码范围外的节点视为不健康。空掩码
或没有健康节点时返回 `std::nullopt`。

## 策略

- `RoundRobinLoadBalancer` 从上次选中节点的下一个位置开始查找，按顺序轮流使用
  健康节点。
- `LeastInflightLoadBalancer` 选择在途计数最小的健康节点。多个节点计数相同时，
  从上次选中位置之后开始扫描，使相同负载均匀分布。

## 在途计数

`Select()` 只读取已有计数，不修改节点状态。单线程或调用方自行串行化“选择并
增加计数”时，可以配合 `IncrementInflight()` 与 `DecrementInflight()`。
多调用方并发时使用 `Acquire()`：它在一个临界区内完成选择和递增，并返回
`InflightGuard`。保护对象析构或移动赋值时自动递减原节点计数，负载均衡器必须比
所有保护对象存活更久。

越界索引会被忽略。递增在 `std::size_t` 最大值处饱和，递减不会低于零。

## 并发约束

两个策略都用各自的 `std::mutex` 保护选择游标，最少在途策略还用同一把锁保护
计数。调用方不得在 `Select()` 或 `Acquire()` 执行期间修改传入的健康掩码。
