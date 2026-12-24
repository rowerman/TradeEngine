#pragma once

#include <cstddef>
#include <memory_resource>

namespace te::mem {

class TcMallocResource : public std::pmr::memory_resource {
 public:
  TcMallocResource() noexcept = default;
  ~TcMallocResource() override = default;

 protected:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override;
  void do_deallocate(
      void* p,
      std::size_t bytes,
      std::size_t alignment) noexcept override;
  bool do_is_equal(
      const std::pmr::memory_resource& other) const noexcept override;
};

std::pmr::memory_resource* GetDefaultTcMallocResource() noexcept;

}  // namespace te::mem
