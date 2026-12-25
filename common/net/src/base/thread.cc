#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "te/net/base/thread.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/current_thread.h"

#include <pthread.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace te::net {

namespace {

std::atomic<int> g_num_created{0};

}  // namespace

struct Thread::State {
  State(ThreadFunc func, std::string name)
      : func(std::move(func)), name(std::move(name)), tid(0), ready(1) {}

  ThreadFunc func;
  std::string name;
  std::atomic<pid_t> tid;
  CountDownLatch ready;
};

Thread::Thread(ThreadFunc func, std::string name)
    : thread_(),
      state_(),
      started_(false),
      joined_(false) {
  const int created =
      g_num_created.fetch_add(1, std::memory_order_relaxed) + 1;
  if (name.empty()) {
    name = "Thread" + std::to_string(created);
  }
  state_ = std::make_shared<State>(std::move(func), std::move(name));
}

Thread::~Thread() {
  if (!joined_.load(std::memory_order_acquire) && thread_.joinable()) {
    thread_.detach();
  }
}

void Thread::Start() {
  if (started_.load(std::memory_order_acquire)) {
    throw std::logic_error("Thread already started");
  }

  const std::shared_ptr<State> state = state_;
  thread_ = std::thread([state]() {
    try {
      state->tid.store(
          static_cast<pid_t>(current_thread::Tid()),
          std::memory_order_release);
      current_thread::SetName(state->name.c_str());

      char os_name[16] = {};
      const std::size_t copy_length =
          state->name.size() < 15 ? state->name.size() : 15;
      for (std::size_t i = 0; i < copy_length; ++i) {
        os_name[i] = state->name[i];
      }
      (void)::pthread_setname_np(::pthread_self(), os_name);
    } catch (...) {
    }

    state->ready.CountDown();

    try {
      if (state->func) {
        state->func();
      }
    } catch (const std::exception& ex) {
      std::fprintf(stderr, "te::net::Thread[%s] uncaught exception: %s\n",
                   state->name.c_str(), ex.what());
    } catch (...) {
      std::fprintf(stderr, "te::net::Thread[%s] uncaught unknown exception\n",
                   state->name.c_str());
    }
  });

  state->ready.Wait();
  started_.store(true, std::memory_order_release);
}

void Thread::Join() {
  if (!started_.load(std::memory_order_acquire) ||
      joined_.load(std::memory_order_acquire)) {
    return;
  }

  if (thread_.joinable()) {
    thread_.join();
  }
  joined_.store(true, std::memory_order_release);
}

pid_t Thread::Tid() const noexcept {
  return state_->tid.load(std::memory_order_acquire);
}

const std::string& Thread::Name() const noexcept {
  return state_->name;
}

int Thread::NumCreated() noexcept {
  return g_num_created.load(std::memory_order_relaxed);
}

}  // namespace te::net
