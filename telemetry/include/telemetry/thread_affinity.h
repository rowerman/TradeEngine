#pragma once

#include <iosfwd>

namespace telemetry {

// 将当前线程绑定到指定 CPU；失败时返回 false，并向 log 或 stderr 写入原因。
[[nodiscard]] bool PinCurrentThread(
    int core_id,
    std::ostream* log = nullptr);

// 锁定当前及后续映射的进程内存；失败时返回 false 并记录原因。
[[nodiscard]] bool LockProcessMemory(std::ostream* log = nullptr);

// 设置当前线程的 SCHED_FIFO 优先级；权限不足时记录降级日志并返回 false。
[[nodiscard]] bool SetRealtimePriority(
    int priority,
    std::ostream* log = nullptr);

}  // namespace telemetry
