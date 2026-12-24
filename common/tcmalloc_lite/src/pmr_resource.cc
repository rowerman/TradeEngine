#include "te/mem/pmr_resource.h"

#include "te/mem/tcmalloc_lite.h"

#include <cstddef>
#include <mutex>
#include <new>

namespace te::mem {
namespace {

alignas(TcMallocResource) static std::byte
    g_default_resource_storage[sizeof(TcMallocResource)];
static std::once_flag g_default_resource_once;

void ConstructDefaultResource() noexcept {
  ::new (static_cast<void*>(g_default_resource_storage)) TcMallocResource;
}

}  // namespace

void* TcMallocResource::do_allocate(
    std::size_t bytes,
    std::size_t alignment) {
  void* const ptr = AllocateAligned(bytes, alignment);
  if (ptr == nullptr) {
    throw std::bad_alloc();
  }
  return ptr;
}

void TcMallocResource::do_deallocate(
    void* p,
    std::size_t bytes,
    std::size_t alignment) noexcept {
  DeallocateAligned(p, bytes, alignment);
}

bool TcMallocResource::do_is_equal(
    const std::pmr::memory_resource& other) const noexcept {
  return dynamic_cast<const TcMallocResource*>(&other) != nullptr;
}

std::pmr::memory_resource* GetDefaultTcMallocResource() noexcept {
  std::call_once(
      g_default_resource_once,
      ConstructDefaultResource);
  return std::launder(
      reinterpret_cast<TcMallocResource*>(g_default_resource_storage));
}

}  // namespace te::mem
