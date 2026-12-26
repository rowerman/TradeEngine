#include "thread_buffer.h"

#include <algorithm>
#include <memory>
#include <utility>

#include <sys/syscall.h>
#include <unistd.h>

namespace te::tracing::internal {

namespace {

std::uint32_t CurrentOsThreadId() noexcept {
  return static_cast<std::uint32_t>(::syscall(SYS_gettid));
}

ThreadBufferTlsProxy& CurrentThreadProxy() {
  thread_local ThreadBufferTlsProxy proxy;
  return proxy;
}

std::uint64_t NextRegistryId() noexcept {
  static std::atomic<std::uint64_t> next_id{1};
  return next_id.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

ThreadTraceBuffer::ThreadTraceBuffer(std::uint64_t epoch,
                                     std::uint32_t thread_id)
    : epoch_(epoch),
      thread_id_(thread_id),
      ring_(std::make_unique<RingBuffer>()) {}

ThreadTraceBuffer::~ThreadTraceBuffer() = default;

bool ThreadTraceBuffer::TryPush(const TraceRecord& record) noexcept {
  if (IsRetired()) {
    return false;
  }

  TraceRecord queued_record = record;
  const std::uint64_t next_sequence = sequence_ + 1;
  queued_record.thread_id = thread_id_;
  queued_record.sequence = next_sequence;
  if (!ring_->TryPush(queued_record)) {
    dropped_count_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  sequence_ = next_sequence;
  last_produce_ns_.store(record.timestamp_ns, std::memory_order_release);
  return true;
}

bool ThreadTraceBuffer::TryPop(TraceRecord& out) noexcept {
  return ring_->TryPop(out);
}

std::size_t ThreadTraceBuffer::Drain(std::vector<TraceRecord>& out,
                                     std::size_t max_items) {
  std::size_t drained = 0;
  TraceRecord record{};
  while (drained < max_items && TryPop(record)) {
    out.push_back(record);
    ++drained;
  }
  return drained;
}

std::uint64_t ThreadTraceBuffer::DroppedCount() const noexcept {
  return dropped_count_.load(std::memory_order_relaxed);
}

bool ThreadTraceBuffer::IsRetired() const noexcept {
  return retired_.load(std::memory_order_acquire);
}

void ThreadTraceBuffer::MarkRetired() noexcept {
  retired_.store(true, std::memory_order_release);
}

bool ThreadTraceBuffer::IsProducerDetached() const noexcept {
  return producer_detached_.load(std::memory_order_acquire);
}

void ThreadTraceBuffer::MarkProducerDetached() noexcept {
  retired_.store(true, std::memory_order_release);
  producer_detached_.store(true, std::memory_order_release);
}

std::uint64_t ThreadTraceBuffer::Epoch() const noexcept {
  return epoch_;
}

std::uint32_t ThreadTraceBuffer::ThreadId() const noexcept {
  return thread_id_;
}

std::uint64_t ThreadTraceBuffer::LastProduceNs() const noexcept {
  return last_produce_ns_.load(std::memory_order_acquire);
}

std::size_t ThreadTraceBuffer::ApproxSize() const noexcept {
  return ring_->ApproxSize();
}

ThreadBufferTlsProxy::~ThreadBufferTlsProxy() {
  MarkCurrentProducerDetached();
  buffer_.reset();
}

std::shared_ptr<ThreadTraceBuffer> ThreadBufferTlsProxy::GetOrCreate(
    ThreadBufferRegistry& registry) {
  static_cast<void>(GetOrCreateRaw(registry));
  return buffer_;
}

ThreadTraceBuffer* ThreadBufferTlsProxy::GetOrCreateRaw(
    ThreadBufferRegistry& registry) {
  const std::uint64_t epoch =
      registry.current_epoch_.load(std::memory_order_acquire);
  if (buffer_ && cached_registry_id_ == registry.RegistryId() &&
      cached_epoch_ == epoch &&
      buffer_->Epoch() == epoch && !buffer_->IsRetired()) {
    return buffer_.get();
  }

  std::shared_ptr<ThreadTraceBuffer> next =
      registry.AcquireThreadBuffer(CurrentOsThreadId());
  MarkCurrentProducerDetached();
  buffer_ = std::move(next);
  cached_registry_id_ = registry.RegistryId();
  cached_epoch_ = buffer_->Epoch();
  return buffer_.get();
}

void ThreadBufferTlsProxy::MarkCurrentProducerDetached() noexcept {
  if (buffer_) {
    buffer_->MarkProducerDetached();
  }
}

ThreadBufferRegistry::ThreadBufferRegistry()
    : registry_id_(NextRegistryId()) {}

ThreadBufferRegistry::~ThreadBufferRegistry() {
  std::vector<std::shared_ptr<ThreadTraceBuffer>> buffers;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    buffers.swap(buffers_);
  }
  for (const std::shared_ptr<ThreadTraceBuffer>& buffer : buffers) {
    buffer->MarkRetired();
  }
}

std::shared_ptr<ThreadTraceBuffer>
ThreadBufferRegistry::GetOrCreateForCurrentThread() {
  return CurrentThreadProxy().GetOrCreate(*this);
}

ThreadTraceBuffer* ThreadBufferRegistry::GetOrCreateRawForCurrentThread() {
  return CurrentThreadProxy().GetOrCreateRaw(*this);
}

std::vector<std::shared_ptr<ThreadTraceBuffer>>
ThreadBufferRegistry::SnapshotBuffers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return buffers_;
}

std::size_t ThreadBufferRegistry::ReapRetiredEmpty() {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto remove_begin =
      std::remove_if(buffers_.begin(), buffers_.end(),
                     [](const std::shared_ptr<ThreadTraceBuffer>& buffer) {
                       if (!buffer->IsProducerDetached()) {
                         return false;
                       }
                       // Acquiring the detach release orders the producer's
                       // completed ring tail store before this relaxed read.
                       return buffer->ApproxSize() == 0;
                     });
  const std::size_t removed =
      static_cast<std::size_t>(std::distance(remove_begin, buffers_.end()));
  buffers_.erase(remove_begin, buffers_.end());
  return removed;
}

std::uint64_t ThreadBufferRegistry::AdvanceEpoch() {
  std::lock_guard<std::mutex> lock(mutex_);
  const std::uint64_t epoch =
      current_epoch_.fetch_add(1, std::memory_order_relaxed) + 1;
  for (const std::shared_ptr<ThreadTraceBuffer>& buffer : buffers_) {
    buffer->MarkRetired();
  }
  return epoch;
}

std::uint64_t ThreadBufferRegistry::ResetForNewEpoch() {
  return AdvanceEpoch();
}

std::uint64_t ThreadBufferRegistry::CurrentEpoch() const noexcept {
  return current_epoch_.load(std::memory_order_acquire);
}

std::shared_ptr<ThreadTraceBuffer>
ThreadBufferRegistry::AcquireThreadBuffer(std::uint32_t thread_id) {
  for (;;) {
    const std::uint64_t epoch =
        current_epoch_.load(std::memory_order_acquire);
    std::shared_ptr<ThreadTraceBuffer> candidate =
        std::make_shared<ThreadTraceBuffer>(epoch, thread_id);
    std::lock_guard<std::mutex> lock(mutex_);
    if (current_epoch_.load(std::memory_order_relaxed) != epoch) {
      continue;
    }
    buffers_.push_back(candidate);
    return candidate;
  }
}

std::uint64_t ThreadBufferRegistry::RegistryId() const noexcept {
  return registry_id_;
}

std::shared_ptr<ThreadTraceBuffer> GetOrCreateForCurrentThread(
    ThreadBufferRegistry& registry) {
  return registry.GetOrCreateForCurrentThread();
}

}  // namespace te::tracing::internal
