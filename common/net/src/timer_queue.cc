#include "te/net/timer_queue.h"

#include "te/net/base/logging.h"
#include "te/net/base/timestamp.h"
#include "te/net/event_loop.h"
#include "te/net/timer_id.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sys/timerfd.h>
#include <unistd.h>
#include <utility>

namespace te::net {

namespace {

int CreateTimerfd() {
  const int timerfd =
      ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (timerfd < 0) {
    LOG_SYSFATAL << "Failed in timerfd_create";
  }
  return timerfd;
}

struct timespec HowMuchTimeFromNow(Timer::TimePoint when) {
  const auto now = std::chrono::steady_clock::now();
  constexpr auto kMinWait = std::chrono::nanoseconds(100 * 1000);  // 100 us
  constexpr int64_t kNsPerSec = 1000000000LL;
  constexpr auto kMaxWait =
      std::chrono::nanoseconds(std::numeric_limits<int64_t>::max() / 2);

  if (when <= now) {
    return {0, static_cast<long>(kMinWait.count())};
  }
  const auto diff_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(when - now);
  const auto clamped = std::clamp(diff_ns, kMinWait, kMaxWait);

  struct timespec ts;
  ts.tv_sec = static_cast<time_t>(clamped.count() / kNsPerSec);
  ts.tv_nsec = static_cast<long>(clamped.count() % kNsPerSec);
  return ts;
}

void ReadTimerfd(int timerfd) {
  uint64_t howmany = 0;
  ssize_t n = 0;
  do {
    n = ::read(timerfd, &howmany, sizeof(howmany));
  } while (n < 0 && errno == EINTR);
  if (n != sizeof(howmany)) {
    if (n < 0 && errno == EAGAIN) {
      return;
    }
    LOG_SYSERR << "TimerQueue::HandleRead() reads " << n
               << " bytes instead of 8";
  }
}

void ResetTimerfd(int timerfd, Timer::TimePoint expiration) {
  struct itimerspec new_value;
  struct itimerspec old_value;
  std::memset(&new_value, 0, sizeof(new_value));
  std::memset(&old_value, 0, sizeof(old_value));
  new_value.it_value = HowMuchTimeFromNow(expiration);
  const int ret = ::timerfd_settime(timerfd, 0, &new_value, &old_value);
  if (ret != 0) {
    LOG_SYSERR << "timerfd_settime() failed";
  }
}

}  // namespace

TimerQueue::TimerQueue(EventLoop* loop)
    : loop_(loop),
      timerfd_(CreateTimerfd()),
      timerfd_channel_(loop, timerfd_),
      calling_expired_timers_(false) {
  timerfd_channel_.SetReadCallback([this](Timestamp) { HandleRead(); });
  timerfd_channel_.EnableReading();
}

TimerQueue::~TimerQueue() {
  timerfd_channel_.DisableAll();
  timerfd_channel_.Remove();
  ::close(timerfd_);
}

TimerId TimerQueue::AddTimer(TimerCallback cb, TimePoint when,
                             double interval) {
  auto timer = std::make_unique<Timer>(std::move(cb), when, interval);
  const TimerId id(timer.get(), timer->Sequence());
  if (loop_->IsInLoopThread()) {
    AddTimerInLoop(std::move(timer));
  } else {
    auto holder = std::make_shared<std::unique_ptr<Timer>>(std::move(timer));
    loop_->QueueInLoop(
        [this, holder]() { AddTimerInLoop(std::move(*holder)); });
  }
  return id;
}

void TimerQueue::Cancel(TimerId timer_id) {
  loop_->RunInLoop([this, timer_id]() { CancelInLoop(timer_id); });
}

void TimerQueue::AddTimerInLoop(std::unique_ptr<Timer> timer) {
  loop_->AssertInLoopThread();
  const TimePoint when = timer->Expiration();
  const bool earliest_changed = Insert(std::move(timer));
  if (earliest_changed) {
    ResetTimerfd(timerfd_, when);
  }
}

void TimerQueue::CancelInLoop(TimerId timer_id) {
  loop_->AssertInLoopThread();
  if (timer_id.timer_ == nullptr) {
    return;
  }
  const ActiveTimer key(timer_id.timer_, timer_id.sequence_);
  auto it = active_timers_.find(key);
  if (it != active_timers_.end()) {
    timers_.erase(Entry(it->second->Expiration(), it->second.get()));
    active_timers_.erase(it);
  } else if (calling_expired_timers_) {
    canceling_timers_.insert(key);
  }
}

void TimerQueue::HandleRead() {
  loop_->AssertInLoopThread();
  const TimePoint now = std::chrono::steady_clock::now();
  ReadTimerfd(timerfd_);

  std::vector<std::unique_ptr<Timer>> expired = GetExpired(now);

  canceling_timers_.clear();
  calling_expired_timers_ = true;
  try {
    for (const auto& timer : expired) {
      const ActiveTimer key(timer.get(), timer->Sequence());
      if (canceling_timers_.empty() ||
          canceling_timers_.find(key) == canceling_timers_.end()) {
        timer->Run();
      }
    }
  } catch (...) {
    calling_expired_timers_ = false;
    Reset(std::move(expired), now);
    throw;
  }
  calling_expired_timers_ = false;
  Reset(std::move(expired), now);
}

std::vector<std::unique_ptr<Timer>> TimerQueue::GetExpired(TimePoint now) {
  std::vector<std::unique_ptr<Timer>> expired;
  const Entry sentry(now, reinterpret_cast<Timer*>(UINTPTR_MAX));
  auto end = timers_.lower_bound(sentry);

  for (auto it = timers_.begin(); it != end; ++it) {
    Timer* timer = it->second;
    const ActiveTimer key(timer, timer->Sequence());
    auto active_it = active_timers_.find(key);
    if (active_it != active_timers_.end()) {
      expired.push_back(std::move(active_it->second));
      active_timers_.erase(active_it);
    } else {
      LOG_ERROR << "TimerQueue::GetExpired() missing timer in active_timers_";
    }
  }
  timers_.erase(timers_.begin(), end);
  return expired;
}

void TimerQueue::Reset(std::vector<std::unique_ptr<Timer>> expired,
                       TimePoint now) {
  for (auto& timer : expired) {
    const ActiveTimer key(timer.get(), timer->Sequence());
    if (timer->Repeat() &&
        canceling_timers_.find(key) == canceling_timers_.end()) {
      timer->Restart(now);
      Insert(std::move(timer));
    }
  }
  canceling_timers_.clear();

  if (!timers_.empty()) {
    const TimePoint next_expire = timers_.begin()->second->Expiration();
    if (next_expire != TimePoint{}) {
      ResetTimerfd(timerfd_, next_expire);
    }
  }
}

bool TimerQueue::Insert(std::unique_ptr<Timer> timer) {
  loop_->AssertInLoopThread();
  const TimePoint when = timer->Expiration();
  const bool earliest_changed =
      timers_.empty() || when < timers_.begin()->first;

  Timer* raw = timer.get();
  const ActiveTimer active_key(raw, raw->Sequence());
  auto [active_it, active_inserted] =
      active_timers_.emplace(active_key, std::move(timer));
  try {
    timers_.emplace(when, raw);
  } catch (...) {
    if (active_inserted) {
      active_timers_.erase(active_it);
    }
    throw;
  }
  return earliest_changed;
}

}  // namespace te::net
