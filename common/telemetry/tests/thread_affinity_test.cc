#include "telemetry/thread_affinity.h"

#include <gtest/gtest.h>

#include <pthread.h>
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <sstream>

namespace {

int FirstAllowedCpu() {
  cpu_set_t affinity;
  CPU_ZERO(&affinity);
  if (pthread_getaffinity_np(
          pthread_self(), sizeof(affinity), &affinity) != 0) {
    return -1;
  }
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &affinity)) {
      return cpu;
    }
  }
  return -1;
}

int WaitForChild(pid_t child) {
  int status = 0;
  pid_t result = -1;
  do {
    result = waitpid(child, &status, 0);
  } while (result < 0 && errno == EINTR);
  if (result < 0) {
    return -1;
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

TEST(ThreadAffinityTest, RejectsInvalidCoreAndLogsFailure) {
  std::ostringstream log;

  EXPECT_FALSE(telemetry::PinCurrentThread(-1, &log));
  EXPECT_FALSE(telemetry::PinCurrentThread(CPU_SETSIZE, &log));
  EXPECT_NE(log.str().find("CPU 绑核失败"), std::string::npos);
}

TEST(ThreadAffinityTest, PinsChildThreadToAllowedCpu) {
  const pid_t child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    const int cpu = FirstAllowedCpu();
    if (cpu < 0) {
      _exit(2);
    }

    std::ostringstream log;
    if (!telemetry::PinCurrentThread(cpu, &log)) {
      _exit(3);
    }

    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    if (pthread_getaffinity_np(
            pthread_self(), sizeof(affinity), &affinity) != 0 ||
        CPU_COUNT(&affinity) != 1 || !CPU_ISSET(cpu, &affinity)) {
      _exit(4);
    }
    _exit(0);
  }

  EXPECT_EQ(WaitForChild(child), 0);
}

TEST(ThreadAffinityTest, LocksMemoryOrLogsGracefulFailure) {
  const pid_t child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    std::ostringstream log;
    const bool locked = telemetry::LockProcessMemory(&log);
    if (!locked && log.str().empty()) {
      _exit(2);
    }
    _exit(0);
  }

  EXPECT_EQ(WaitForChild(child), 0);
}

TEST(ThreadAffinityTest, RejectsInvalidRealtimePriority) {
  std::ostringstream log;

  EXPECT_FALSE(telemetry::SetRealtimePriority(0, &log));
  EXPECT_FALSE(telemetry::SetRealtimePriority(100, &log));
  EXPECT_NE(log.str().find("实时调度参数设置失败"), std::string::npos);
}

TEST(ThreadAffinityTest, SetsRealtimePriorityOrLogsFallback) {
  const pid_t child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    std::ostringstream log;
    const bool applied = telemetry::SetRealtimePriority(20, &log);
    if (!applied &&
        log.str().find("已降级为默认调度") == std::string::npos) {
      _exit(2);
    }
    _exit(0);
  }

  EXPECT_EQ(WaitForChild(child), 0);
}

}  // namespace
