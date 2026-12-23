#pragma once

#include "te/net/base/noncopyable.h"

namespace te::net {

template <typename T>
class ThreadLocalSingleton : public NonCopyable {
 public:
  static T& Instance() {
    static thread_local Holder holder;
    if (holder.ptr == nullptr) {
      holder.ptr = new T();
      t_value_ = holder.ptr;
    }
    return *holder.ptr;
  }

  static T* Pointer() noexcept {
    return t_value_;
  }

 private:
  struct Holder {
    T* ptr = nullptr;

    ~Holder() {
      T* const p = ptr;
      ptr = nullptr;
      t_value_ = nullptr;
      delete p;
    }
  };

  static inline thread_local T* t_value_ = nullptr;

  ThreadLocalSingleton() = delete;
  ~ThreadLocalSingleton() = delete;
};

}  // namespace te::net
