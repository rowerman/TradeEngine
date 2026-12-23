#include "telemetry/thread_affinity.h"

#include <cerrno>
#include <cstring>
#include <iostream>
#include <ostream>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>

namespace telemetry {
namespace {

std::ostream& LogTarget(std::ostream* log) {
  return log != nullptr ? *log : std::cerr;
}

void LogSystemFailure(
    std::ostream& log,
    const char* operation,
    int error) {
  log << "[telemetry] " << operation << "失败: "
      << std::strerror(error) << " (" << error << ")\n";
}

}  // namespace

bool PinCurrentThread(int core_id, std::ostream* log) {
  if (core_id < 0 || core_id >= CPU_SETSIZE) {
    LogSystemFailure(LogTarget(log), "CPU 绑核", EINVAL);
    return false;
  }

  cpu_set_t affinity;
  CPU_ZERO(&affinity);
  CPU_SET(core_id, &affinity);
  const int error = pthread_setaffinity_np(
      pthread_self(), sizeof(affinity), &affinity);
  if (error != 0) {
    LogSystemFailure(LogTarget(log), "CPU 绑核", error);
    return false;
  }
  return true;
}

bool LockProcessMemory(std::ostream* log) {
  if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
    LogSystemFailure(LogTarget(log), "进程内存锁页", errno);
    return false;
  }
  return true;
}

bool SetRealtimePriority(int priority, std::ostream* log) {
  if (priority <= 0 || priority > sched_get_priority_max(SCHED_FIFO)) {
    LogSystemFailure(LogTarget(log), "实时调度参数设置", EINVAL);
    return false;
  }

  sched_param parameters{};
  parameters.sched_priority = priority;
  const int error = pthread_setschedparam(
      pthread_self(), SCHED_FIFO, &parameters);
  if (error != 0) {
    std::ostream& target = LogTarget(log);
    target << "[telemetry] 实时调度优先级 " << priority
           << " 设置失败，已降级为默认调度: "
           << std::strerror(error) << " (" << error << ")\n";
    return false;
  }
  return true;
}

}  // namespace telemetry
