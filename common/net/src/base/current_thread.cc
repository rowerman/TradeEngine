#include "te/net/base/current_thread.h"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

namespace te::net::current_thread {

namespace {

constexpr int64_t kMicrosecondsPerSecond = 1000000;

}  // namespace

void CacheTid() noexcept {
  if (t_cached_tid != 0) {
    return;
  }

  t_cached_tid = static_cast<int>(::syscall(SYS_gettid));
  const int written = std::snprintf(
      t_tid_string, sizeof(t_tid_string), "%d", t_cached_tid);
  if (written < 0) {
    t_tid_string[0] = '\0';
    t_tid_string_length = 0;
    return;
  }

  const int capacity = static_cast<int>(sizeof(t_tid_string));
  t_tid_string_length = written < capacity ? written : capacity - 1;
}

const char* TidString() noexcept {
  (void)Tid();
  return t_tid_string;
}

int TidStringLength() noexcept {
  (void)Tid();
  return t_tid_string_length;
}

const char* Name() noexcept {
  return t_thread_name;
}

void SetName(const char* name) noexcept {
  constexpr std::size_t kCapacity = sizeof(t_thread_name);
  std::size_t length = 0;
  if (name != nullptr) {
    while (length + 1 < kCapacity && name[length] != '\0') {
      t_thread_name[length] = name[length];
      ++length;
    }
  }
  t_thread_name[length] = '\0';
}

bool IsMainThread() noexcept {
  return static_cast<pid_t>(Tid()) == ::getpid();
}

void SleepUsec(int64_t usec) noexcept {
  if (usec <= 0) {
    return;
  }

  timespec request{};
  request.tv_sec = static_cast<time_t>(usec / kMicrosecondsPerSecond);
  request.tv_nsec =
      static_cast<long>((usec % kMicrosecondsPerSecond) * 1000);

  timespec remaining{};
  while (::nanosleep(&request, &remaining) != 0 && errno == EINTR) {
    request = remaining;
  }
}

}  // namespace te::net::current_thread
