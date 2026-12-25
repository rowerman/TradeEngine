#include "te/net/base/async_logging.h"

#include "te/net/base/log_file.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stdio.h>
#include <utility>
#include <vector>

namespace te::net {

AsyncLogging::AsyncLogging(std::string basename,
                           off_t roll_size,
                           int flush_interval,
                           std::size_t max_buffers_to_write)
    : basename_(std::move(basename)),
      roll_size_(roll_size),
      flush_interval_(flush_interval),
      max_buffers_to_write_(max_buffers_to_write),
      lifecycle_mutex_(),
      mutex_(),
      condition_(),
      latch_(1),
      running_(false),
      started_(false),
      thread_(),
      buffers_(),
      current_buffer_(std::make_unique<Buffer>()),
      next_buffer_(std::make_unique<Buffer>()) {}

AsyncLogging::~AsyncLogging() { Stop(); }

void AsyncLogging::Append(const char* logline, int len) {
  if (logline == nullptr || len <= 0) {
    return;
  }

  std::size_t remaining = static_cast<std::size_t>(len);
  const char* data = logline;
  bool notify = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_ && !running_.load(std::memory_order_acquire)) {
      return;
    }

    for (;;) {
      if (current_buffer_ == nullptr) {
        current_buffer_ = std::make_unique<Buffer>();
      }
      if (current_buffer_->Avail() == 0) {
        RotateCurrentBuffer(buffers_);
        notify = true;
      }
      if (remaining == 0) {
        break;
      }

      const std::size_t available =
          static_cast<std::size_t>(current_buffer_->Avail());
      const std::size_t chunk = remaining < available ? remaining : available;
      current_buffer_->Append(data, chunk);
      data += chunk;
      remaining -= chunk;
    }
  }

  if (notify) {
    condition_.notify_one();
  }
}

void AsyncLogging::Start() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
      return;
    }
    running_ = true;
    started_ = true;
  }

  try {
    thread_ =
        std::make_unique<Thread>([this]() { ThreadRoutine(); }, "AsyncLogging");
    thread_->Start();
  } catch (...) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = false;
      started_ = false;
      thread_.reset();
    }
    throw;
  }

  latch_.Wait();
}

void AsyncLogging::Stop() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_.load(std::memory_order_acquire)) {
      return;
    }
    running_ = false;
    condition_.notify_one();
  }
  if (thread_ != nullptr) {
    thread_->Join();
  }
}

void AsyncLogging::ThreadRoutine() {
  latch_.CountDown();
  LogFile output(basename_, roll_size_, false, flush_interval_);
  BufferPtr new_buffer1 = std::make_unique<Buffer>();
  BufferPtr new_buffer2 = std::make_unique<Buffer>();

  while (running_.load(std::memory_order_acquire)) {
    std::vector<BufferPtr> buffers_to_write;
    bool flush_on_timeout = false;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      const int wait_seconds = flush_interval_ > 0 ? flush_interval_ : 1;
      const bool ready = condition_.wait_for(
          lock, std::chrono::seconds(wait_seconds), [this]() {
            return !running_.load(std::memory_order_acquire) ||
                   !buffers_.empty();
          });
      if (!running_.load(std::memory_order_acquire)) {
        break;
      }
      flush_on_timeout = !ready;

      if (!buffers_.empty() || current_buffer_->Length() > 0) {
        buffers_.push_back(std::move(current_buffer_));
        current_buffer_ = std::move(new_buffer1);
        buffers_to_write.swap(buffers_);
        if (next_buffer_ == nullptr) {
          next_buffer_ = std::move(new_buffer2);
        }
      }
    }

    if (buffers_to_write.empty()) {
      if (flush_on_timeout) {
        output.Flush();
      }
      continue;
    }

    WriteBuffers(output, buffers_to_write, true);
    output.Flush();

    if (buffers_to_write.size() > 2) {
      buffers_to_write.resize(2);
    }
    for (BufferPtr& buffer : buffers_to_write) {
      if (buffer == nullptr) {
        continue;
      }
      if (new_buffer1 == nullptr) {
        new_buffer1 = std::move(buffer);
        new_buffer1->Reset();
      } else if (new_buffer2 == nullptr) {
        new_buffer2 = std::move(buffer);
        new_buffer2->Reset();
      }
    }
    buffers_to_write.clear();
  }

  std::vector<BufferPtr> buffers_to_write;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    buffers_to_write.swap(buffers_);
    if (current_buffer_ != nullptr && current_buffer_->Length() > 0) {
      buffers_to_write.push_back(std::move(current_buffer_));
    }
    current_buffer_.reset();
    next_buffer_.reset();
  }
  if (!buffers_to_write.empty()) {
    WriteBuffers(output, buffers_to_write, false);
  }
  output.Flush();
}

void AsyncLogging::WriteBuffers(LogFile& output,
                                std::vector<BufferPtr>& buffers,
                                bool apply_limit) const {
  if (apply_limit && max_buffers_to_write_ > 0 &&
      buffers.size() > max_buffers_to_write_) {
    const std::size_t dropped = buffers.size() - max_buffers_to_write_;
    buffers.resize(max_buffers_to_write_);

    char message[96];
    const int length =
        ::snprintf(message, sizeof(message), "Dropped %zu log buffers\n",
                   dropped);
    if (length > 0) {
      const int capacity = static_cast<int>(sizeof(message)) - 1;
      output.Append(message, length < capacity ? length : capacity);
    }
  }

  for (const BufferPtr& buffer : buffers) {
    if (buffer != nullptr && buffer->Length() > 0) {
      output.Append(buffer->Data(), buffer->Length());
    }
  }
}

void AsyncLogging::RotateCurrentBuffer(std::vector<BufferPtr>& queued_buffers) {
  if (current_buffer_ != nullptr && current_buffer_->Length() > 0) {
    if (max_buffers_to_write_ > 0 &&
        queued_buffers.size() >= max_buffers_to_write_) {
      // Bound producer-side memory during severe disk stalls.
      current_buffer_->Reset();
      return;
    }
    queued_buffers.push_back(std::move(current_buffer_));
  }
  current_buffer_ = std::move(next_buffer_);
  if (current_buffer_ == nullptr) {
    current_buffer_ = std::make_unique<Buffer>();
  }
}

}  // namespace te::net
