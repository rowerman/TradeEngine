# tcmalloc_lite

`common/tcmalloc_lite` 是独立的 C++17 内存分配器库，公开命名空间为
`te::mem`，CMake 目标为 `te_tcmalloc_lite`（别名
`te::tcmalloc_lite`）。当前工程只提供版本占位接口，分配器功能尚未接入。

## 依赖

- 库本身只依赖标准 C++17 运行库和 `Threads::Threads`，不依赖业务模块。
- 后续业务模块可通过 `te::tcmalloc_lite` 链接该库；当前没有调用方。
- 库只包含公开头文件目录，内部头文件不对外暴露。

## 修改注意

- 保持公共头文件在 C++17 和 C++20 下都能消费。
- 保持 sanitizer 选项和线程依赖对测试及消费者正确传递。
- ASan 与 TSan 互斥；TSan 测试须通过 `setarch x86_64 -R` 执行。
- 不得让内部实现暴露 `Span`、`FreeList`、`PageMap` 等类型。
