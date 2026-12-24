#include "te/net/buffer.h"
#include "te/net/sockets_ops.h"

#include <cerrno>
#include <sys/uio.h>

namespace te::net {

ssize_t Buffer::ReadFd(int fd, int* saved_errno) {
  char extrabuf[65536];
  struct iovec vec[2];
  const size_t writable = WritableBytes();
  vec[0].iov_base = BeginWrite();
  vec[0].iov_len = writable;
  vec[1].iov_base = extrabuf;
  vec[1].iov_len = sizeof(extrabuf);

  // When there is enough space in this buffer, don't read into extrabuf.
  // When extrabuf is used, we read at most 128k - 1 bytes at once.
  const int iovcnt = (writable < sizeof(extrabuf)) ? 2 : 1;
  const ssize_t n = sockets::Readv(fd, vec, iovcnt);
  if (n < 0) {
    if (saved_errno != nullptr) {
      *saved_errno = errno;
    }
  } else if (static_cast<size_t>(n) <= writable) {
    writer_index_ += static_cast<size_t>(n);
  } else {
    writer_index_ = buffer_.size();
    Append(extrabuf, static_cast<size_t>(n) - writable);
  }
  return n;
}

}  // namespace te::net
