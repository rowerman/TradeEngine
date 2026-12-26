# ScopedSpan 与埋点宏

`span.h` 和 `macros.h` 提供 C++17 的跨度 RAII、即时事件和编译期埋点裁剪。

## 职责

- `ScopedSpan` 在构造时记录 Begin，在析构或 `Finish()` 时记录一次 End。
- 显式传入 `parent_span_id` 建立父子关系，不依赖线程局部跨度栈，因此可在
  协程跨线程恢复后安全使用。
- `ShouldSample()` 按 `trace_id` 的确定性哈希判断采样，同一链路的父、子跨度
  在采样率不变时得到一致决策。
- `TE_TRACING_ENABLED=0` 时，`ScopedSpan` 保留无状态接口，
  `TE_TRACE_*` 宏丢弃全部参数并展开为 `((void)0)`。

## 依赖与调用关系

- 仅依赖 `te::tracing` 的公开头文件和标准库；运行时通过
  `FlightRecorder::Emit()` 写入记录。
- 业务阶段通过 `TE_TRACE_SCOPE*`、`TE_TRACE_SPAN*` 和
  `TE_TRACE_INSTANT` 调用；需要动态父跨度时直接保存并使用 `span_id()`。

## 修改注意

- 不得引入隐式线程局部跨度栈；跨线程或跨协程时由调用方显式传递
  `parent_span_id`。
- 一个活动跨度只允许产生一次 End；移动会转移活动状态，移动赋值的原目标会
  先结束。
- `ScopedSpan` 只保存 `FlightRecorder` 指针，调用方必须保证记录器在跨度结束
  前仍然有效。
- 禁用分支中的宏参数不应被求值。不要在 `TE_TRACING_ENABLED=0` 时依赖宏声明
  的变量，例如 `TE_TRACE_SCOPE_EX` 的 `name`。
