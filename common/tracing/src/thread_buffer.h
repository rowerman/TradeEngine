#ifndef TE_TRACING_INTERNAL_THREAD_BUFFER_H
#define TE_TRACING_INTERNAL_THREAD_BUFFER_H

#include "common_ds/spsc_ring_buffer.h"
#include "te/tracing/types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace te::tracing::internal {

inline constexpr std::size_t kDefaultThreadBufferCapacity = 4096;

class ThreadTraceBuffer {
 public:
  using RingBuffer = common_ds::SpscRingBuffer<
      TraceRecord, kDefaultThreadBufferCapacity>;

  ThreadTraceBuffer(std::uint64_t epoch, std::uint32_t thread_id);
  ~ThreadTraceBuffer();

  ThreadTraceBuffer(const ThreadTraceBuffer&) = delete;
  ThreadTraceBuffer& operator=(const ThreadTraceBuffer&) = delete;
  ThreadTraceBuffer(ThreadTraceBuffer&&) = delete;
  ThreadTraceBuffer& operator=(ThreadTraceBuffer&&) = delete;

  [[nodiscard]] static constexpr std::size_t Capacity() noexcept {
    return RingBuffer::capacity();
  }

  [[nodiscard]] static constexpr std::size_t UsableCapacity() noexcept {
    return RingBuffer::usable_capacity();
  }

  [[nodiscard]] bool TryPush(const TraceRecord& record) noexcept;
  [[nodiscard]] bool TryPop(TraceRecord& out) noexcept;
  std::size_t Drain(std::vector<TraceRecord>& out, std::size_t max_items);

  [[nodiscard]] std::uint64_t DroppedCount() const noexcept;
  [[nodiscard]] bool IsRetired() const noexcept;
  [[nodiscard]] bool IsProducerDetached() const noexcept;
  void MarkRetired() noexcept;
  void MarkProducerDetached() noexcept;

  [[nodiscard]] std::uint64_t Epoch() const noexcept;
  [[nodiscard]] std::uint32_t ThreadId() const noexcept;
  [[nodiscard]] std::uint64_t LastProduceNs() const noexcept;
  [[nodiscard]] std::size_t ApproxSize() const noexcept;

 private:
  const std::uint64_t epoch_;
  const std::uint32_t thread_id_;
  std::atomic<bool> retired_{false};
  std::atomic<bool> producer_detached_{false};
  std::atomic<std::uint64_t> dropped_count_{0};
  std::uint64_t sequence_{0};
  std::atomic<std::uint64_t> last_produce_ns_{0};
  std::unique_ptr<RingBuffer> ring_;
};

class ThreadBufferRegistry;

// A thread binds to one active ThreadBufferRegistry at a time. Switching to
// another registry detaches and retires its previous buffer.
class ThreadBufferTlsProxy {
 public:
  ThreadBufferTlsProxy() = default;
  ~ThreadBufferTlsProxy();

  ThreadBufferTlsProxy(const ThreadBufferTlsProxy&) = delete;
  ThreadBufferTlsProxy& operator=(const ThreadBufferTlsProxy&) = delete;
  ThreadBufferTlsProxy(ThreadBufferTlsProxy&&) = delete;
  ThreadBufferTlsProxy& operator=(ThreadBufferTlsProxy&&) = delete;

  [[nodiscard]] std::shared_ptr<ThreadTraceBuffer> GetOrCreate(
      ThreadBufferRegistry& registry);

  // Borrowed pointer valid only while this TLS proxy remains attached to the
  // returned buffer.
  [[nodiscard]] ThreadTraceBuffer* GetOrCreateRaw(
      ThreadBufferRegistry& registry);

 private:
  void MarkCurrentProducerDetached() noexcept;

  std::shared_ptr<ThreadTraceBuffer> buffer_;
  std::uint64_t cached_registry_id_{0};
  std::uint64_t cached_epoch_{0};
};

class ThreadBufferRegistry {
 public:
  ThreadBufferRegistry();
  ~ThreadBufferRegistry();

  ThreadBufferRegistry(const ThreadBufferRegistry&) = delete;
  ThreadBufferRegistry& operator=(const ThreadBufferRegistry&) = delete;
  ThreadBufferRegistry(ThreadBufferRegistry&&) = delete;
  ThreadBufferRegistry& operator=(ThreadBufferRegistry&&) = delete;

  [[nodiscard]] std::shared_ptr<ThreadTraceBuffer>
  GetOrCreateForCurrentThread();

  [[nodiscard]] ThreadTraceBuffer* GetOrCreateRawForCurrentThread();

  [[nodiscard]] std::vector<std::shared_ptr<ThreadTraceBuffer>>
  SnapshotBuffers() const;

  // MarkRetired does not authorize reaping. The caller must belong to the ring
  // buffer's single consumer and wait until its producer has detached.
  std::size_t ReapRetiredEmpty();

  // Writers serialize epoch changes with mutex_; readers observe the new epoch
  // with acquire loads.
  std::uint64_t AdvanceEpoch();
  std::uint64_t ResetForNewEpoch();

  [[nodiscard]] std::uint64_t CurrentEpoch() const noexcept;

 private:
  [[nodiscard]] std::shared_ptr<ThreadTraceBuffer> AcquireThreadBuffer(
      std::uint32_t thread_id);
  [[nodiscard]] std::uint64_t RegistryId() const noexcept;

  const std::uint64_t registry_id_;
  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<ThreadTraceBuffer>> buffers_;
  std::atomic<std::uint64_t> current_epoch_{1};

  friend class ThreadBufferTlsProxy;
};

[[nodiscard]] std::shared_ptr<ThreadTraceBuffer>
GetOrCreateForCurrentThread(ThreadBufferRegistry& registry);

}  // namespace te::tracing::internal

static_assert(
    std::atomic<std::uint64_t>::is_always_lock_free,
    "ThreadBufferRegistry IDs must use lock-free 64-bit atomic allocation");

#endif  // TE_TRACING_INTERNAL_THREAD_BUFFER_H
