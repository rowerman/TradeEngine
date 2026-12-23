#pragma once

namespace te::net {

class Copyable {
 protected:
  Copyable() = default;
  ~Copyable() = default;
  Copyable(const Copyable&) = default;
  Copyable& operator=(const Copyable&) = default;
};

}  // namespace te::net
