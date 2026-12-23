# PriceLevel

## 职责

- 维护同一价格档位内订单的 FIFO 双向链表。
- 支持 O(1) 尾部挂单、头部出队和任意节点摘除。
- 同步维护档位总量 `total_qty` 和订单数 `order_count`。

## 依赖关系

- 依赖 `OrderNode` 的链表指针和剩余数量字段。
- 被 `OrderBook` 调用进行挂单、成交出队和撤单。
- 被 L2 档位导出逻辑读取聚合数量。

## 使用约束

- 所有方法均假定单线程独占访问，不提供并发保护。
- `PushBack` 的节点必须未挂入其他价位，`Remove` 的节点必须属于当前价位。
- 部分成交修改 `OrderNode::leaves_qty` 时，调用方必须同步调整
  `PriceLevel::total_qty`。
- 档位变空后由 `OrderBook` 决定何时回收价位对象并发布档位删除增量。
