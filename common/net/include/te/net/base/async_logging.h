#pragma once

#include "te/net/base/countdown_latch.h"
#include "te/net/base/log_stream.h"
#include "te/net/base/noncopyable.h"
#include "te/net/base/thread.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <vector>

namespace te::net {

class LogFile;

class AsyncLogging : public NonCopyable {
 public:
  AsyncLogging(std::string basename,
               off_t roll_size,
               int flush_interval = 3,
               std::size_t max_buffers_to_write = 25);
  ~AsyncLogging();

  void Append(const char* logline, int len);
  void Start();
  void Stop();

 private:
  using Buffer = FixedBuffer<kLargeBuffer>;
  using BufferPtr = std::unique_ptr<Buffer>;

  void ThreadRoutine();
  void WriteBuffers(LogFile& output,
                    std::vector<BufferPtr>& buffers,
                    bool apply_limit) const;
  void RotateCurrentBuffer(std::vector<BufferPtr>& queued_buffers);

  std::string basename_;
  off_t roll_size_;
  int flush_interval_;
  std::size_t max_buffers_to_write_;
  std::mutex lifecycle_mutex_;
  std::mutex mutex_;
  std::condition_variable condition_;
  CountDownLatch latch_;
  std::atomic<bool> running_;
  bool started_;
  std::unique_ptr<Thread> thread_;
  std::vector<BufferPtr> buffers_;
  BufferPtr current_buffer_;
  BufferPtr next_buffer_;
};

}  // namespace te::net
