# RiskGate 根模块

## 负责功能

`riskgate` 是盘前风控网关的根 CMake 目标。当前 Phase 0 只提供可构建、
可测试的工程骨架和公共依赖入口，尚未实现风控业务。

## 调用关系

- 被哪些模块调用：后续由联动层和 `OmsLedger` 接入，当前未接线。
- 调用了哪些模块：公共交易契约和定点价格工具来自
  `trading_common::trading_common`。

## 修改注意事项

- 保持 C++20，并继续通过 `riskgate::riskgate` 暴露公共依赖。
- `RISKGATE_ENABLE_ASAN` 与 `RISKGATE_ENABLE_TSAN` 不能同时开启。
- 新增业务模块时按 `common`、`rules`、`account`、`gateway` 分层，避免
  反向依赖。
- 公共交易类型必须复用 `trading_common`，不得在 RiskGate 内重复定义。
