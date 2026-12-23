#pragma once

#include "te/net/base/noncopyable.h"

#include <pthread.h>

#include <cstdlib>
#include <system_error>

namespace te::net {

// POSIX pthread_key_delete() does NOT run per-thread destructors for
// still-alive threads. All threads that called Value() must exit before
// ~ThreadLocal() runs. For main-thread or process-lifetime storage, prefer
// ThreadLocalSingleton or static lifetime.
template <typename T>
class ThreadLocal : public NonCopyable {
 public:
  ThreadLocal() : key_() {
    const int error =
        ::pthread_key_create(&key_, &ThreadLocal::Destructor);
    if (error != 0) {
      throw std::system_error(error, std::generic_category(),
                              "pthread_key_create");
    }
  }

  ~ThreadLocal() {
    if (::pthread_key_delete(key_) != 0) {
      std::abort();
    }
  }

  T& Value() {
    void* const stored = ::pthread_getspecific(key_);
    if (stored != nullptr) {
      return *static_cast<T*>(stored);
    }

    T* const value = new T();
    const int error = ::pthread_setspecific(key_, value);
    if (error != 0) {
      delete value;
      throw std::system_error(error, std::generic_category(),
                              "pthread_setspecific");
    }
    return *value;
  }

 private:
  static void Destructor(void* value) noexcept {
    static_assert(sizeof(T) > 0, "T must be complete");
    delete static_cast<T*>(value);
  }

  pthread_key_t key_;
};

}  // namespace te::net
