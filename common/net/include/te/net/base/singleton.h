#pragma once

#include "te/net/base/noncopyable.h"

namespace te::net {

template <typename T>
class Singleton : public NonCopyable {
 public:
  static T& Instance() {
    static T instance;
    return instance;
  }

 private:
  Singleton() = delete;
  ~Singleton() = delete;
};

}  // namespace te::net
