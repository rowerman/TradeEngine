#pragma once

#include <cstdint>

namespace te::net::current_thread {

inline constexpr int kTidStringCapacity = 32;
inline constexpr int kThreadNameCapacity = 256;

inline thread_local int t_cached_tid = 0;
inline thread_local char t_tid_string[kTidStringCapacity] = {};
inline thread_local int t_tid_string_length = 0;
inline thread_local char t_thread_name[kThreadNameCapacity] = {};

void CacheTid() noexcept;

inline int Tid() noexcept {
  if (__builtin_expect(t_cached_tid == 0, 0)) {
    CacheTid();
  }
  return t_cached_tid;
}

const char* TidString() noexcept;
int TidStringLength() noexcept;
const char* Name() noexcept;
void SetName(const char* name) noexcept;
bool IsMainThread() noexcept;
void SleepUsec(int64_t usec) noexcept;

}  // namespace te::net::current_thread
