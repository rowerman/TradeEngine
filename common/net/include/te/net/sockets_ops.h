#pragma once

#include <cstddef>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>

namespace te::net::sockets {

socklen_t SockAddrLen(const struct sockaddr* addr) noexcept;

int CreateNonblocking(sa_family_t family, int* saved_errno = nullptr) noexcept;
int CreateNonblockingOrDie(sa_family_t family);

int Connect(int sockfd, const struct sockaddr* addr) noexcept;
bool Bind(int sockfd, const struct sockaddr* addr,
          int* saved_errno = nullptr) noexcept;
bool Listen(int sockfd, int backlog = SOMAXCONN,
            int* saved_errno = nullptr) noexcept;
int Accept(int sockfd, struct sockaddr_storage* addr,
           int* saved_errno = nullptr) noexcept;

ssize_t Read(int sockfd, void* buf, size_t count) noexcept;
ssize_t Readv(int sockfd, const struct iovec* iov, int iovcnt) noexcept;
ssize_t Write(int sockfd, const void* buf, size_t count) noexcept;
void Close(int sockfd) noexcept;
void ShutdownWrite(int sockfd) noexcept;

struct sockaddr_storage GetLocalAddr(int sockfd) noexcept;
struct sockaddr_storage GetPeerAddr(int sockfd) noexcept;
int GetSocketError(int sockfd) noexcept;
bool IsSelfConnect(int sockfd) noexcept;

bool SetReuseAddr(int sockfd, bool on) noexcept;
bool SetReusePort(int sockfd, bool on) noexcept;
bool SetTcpNoDelay(int sockfd, bool on) noexcept;
bool SetKeepAlive(int sockfd, bool on) noexcept;
bool SetRcvBuf(int sockfd, int bytes) noexcept;
bool SetSndBuf(int sockfd, int bytes) noexcept;

void ToIp(char* buf, size_t size, const struct sockaddr* addr) noexcept;
void ToIpPort(char* buf, size_t size, const struct sockaddr* addr) noexcept;

}  // namespace te::net::sockets
