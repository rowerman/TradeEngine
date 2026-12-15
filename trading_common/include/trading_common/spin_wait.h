#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace trading {

inline constexpr std::size_t kSpinWaitPauseIterations = 64;

enum class SpinWaitPolicy : std::uint8_t {
  kTiered,
  kPinnedBusyWait,
};

// 发出与当前架构匹配的 CPU 退让提示，不主动让出执行线程。
inline void CpuRelax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
  __asm__ __volatile__("yield" ::: "memory");
#else
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// 记录连续等待阶段：分级模式先自旋，绑核模式始终忙等。
class SpinWait {
 public:
  explicit constexpr SpinWait(
      SpinWaitPolicy policy = SpinWaitPolicy::kTiered,
      std::size_t pause_iterations = kSpinWaitPauseIterations) noexcept
      : policy_(policy), pause_iterations_(pause_iterations) {}

  // 返回本次等待是否让出了线程。
  bool Wait() noexcept {
    if (policy_ == SpinWaitPolicy::kPinnedBusyWait) {
      CpuRelax();
      return false;
    }
    if (pause_iterations_completed_ < pause_iterations_) {
      CpuRelax();
      ++pause_iterations_completed_;
      return false;
    }
    std::this_thread::yield();
    return true;
  }

  // 在等待目标达成后开始新一轮退避。
  void Reset() noexcept {
    pause_iterations_completed_ = 0;
  }

 private:
  SpinWaitPolicy policy_;
  std::size_t pause_iterations_;
  std::size_t pause_iterations_completed_{0};
};

}  // namespace trading
