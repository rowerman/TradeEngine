#include "te/net/tcp_connection.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/logging.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/sockets_ops.h"

#include <algorithm>
#include <any>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<int> failures{0};

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

static_assert(!std::is_copy_constructible_v<te::net::TcpConnection>);
static_assert(!std::is_copy_assignable_v<te::net::TcpConnection>);

struct TcpPair {
  int server_fd{-1};
  int client_fd{-1};
  te::net::InetAddress local_addr;
  te::net::InetAddress peer_addr;
};

TcpPair CreateLoopbackTcpPair() {
  TcpPair pair;
  const int listen_fd = te::net::sockets::CreateNonblocking(AF_INET);
  CHECK(listen_fd >= 0);
  if (listen_fd < 0) {
    return pair;
  }

  te::net::sockets::SetReuseAddr(listen_fd, true);
  te::net::InetAddress bind_addr(0, true, false);
  CHECK(te::net::sockets::Bind(listen_fd, bind_addr.GetSockAddr()));
  CHECK(te::net::sockets::Listen(listen_fd));

  te::net::InetAddress bound(te::net::sockets::GetLocalAddr(listen_fd));
  CHECK(bound.Valid());

  const int client_fd =
      ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  CHECK(client_fd >= 0);
  if (client_fd < 0) {
    te::net::sockets::Close(listen_fd);
    return pair;
  }

  CHECK(te::net::sockets::Connect(client_fd, bound.GetSockAddr()) == 0);

  struct pollfd pfd {};
  pfd.fd = listen_fd;
  pfd.events = POLLIN;
  CHECK(::poll(&pfd, 1, 2000) > 0);

  struct sockaddr_storage peer_storage {};
  const int server_fd = te::net::sockets::Accept(listen_fd, &peer_storage);
  te::net::sockets::Close(listen_fd);
  CHECK(server_fd >= 0);
  if (server_fd < 0) {
    te::net::sockets::Close(client_fd);
    return pair;
  }

  pair.server_fd = server_fd;
  pair.client_fd = client_fd;
  pair.local_addr = te::net::InetAddress(te::net::sockets::GetLocalAddr(server_fd));
  pair.peer_addr = te::net::InetAddress(peer_storage);
  return pair;
}

bool WriteAll(int fd, const void* data, size_t len) {
  const char* p = static_cast<const char*>(data);
  size_t remaining = len;
  while (remaining > 0) {
    const ssize_t n = ::write(fd, p, remaining);
    if (n > 0) {
      p += n;
      remaining -= static_cast<size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

bool ReadExact(int fd, std::string* out, size_t len) {
  out->clear();
  out->reserve(len);
  char buf[16384];
  while (out->size() < len) {
    const size_t want = std::min(sizeof(buf), len - out->size());
    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 5000);
    if (pr <= 0) {
      return false;
    }
    const ssize_t n = ::read(fd, buf, want);
    if (n > 0) {
      out->append(buf, static_cast<size_t>(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

bool ReadUntilEof(int fd, std::string* out) {
  out->clear();
  char buf[16384];
  for (;;) {
    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 5000);
    if (pr <= 0) {
      return false;
    }
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      out->append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      return true;
    } else if (errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
}

void WaitForLoopFence(te::net::EventLoop* loop) {
  te::net::CountDownLatch done(1);
  loop->QueueInLoop([&]() { done.CountDown(); });
  done.Wait();
}

void TestLifecycleAndContext() {
  TcpPair pair = CreateLoopbackTcpPair();
  CHECK(pair.server_fd >= 0);

  te::net::EventLoopThread loop_thread(nullptr, "tcpconn_life");
  te::net::EventLoop* loop = loop_thread.StartLoop();
  CHECK(loop != nullptr);

  std::weak_ptr<te::net::TcpConnection> weak_conn;
  std::atomic<int> conn_cb_count{0};
  std::atomic<bool> saw_connected{false};
  std::atomic<bool> saw_disconnected{false};

  {
    auto conn = std::make_shared<te::net::TcpConnection>(
        loop, "life-conn", pair.server_fd, pair.local_addr, pair.peer_addr);
    weak_conn = conn;

    CHECK(conn->GetLoop() == loop);
    CHECK(conn->Name() == "life-conn");
    CHECK(conn->LocalAddress().Port() == pair.local_addr.Port());
    CHECK(conn->PeerAddress().Port() == pair.peer_addr.Port());
    CHECK(!conn->Connected());
    CHECK(!conn->Disconnected());
    CHECK(conn->InputBuffer() != nullptr);
    CHECK(conn->OutputBuffer() != nullptr);

    conn->SetContext(std::any(42));
    CHECK(conn->GetContext().has_value());
    CHECK(std::any_cast<int>(conn->GetContext()) == 42);
    *std::any_cast<int>(conn->GetMutableContext()) = 99;
    CHECK(std::any_cast<int>(conn->GetContext()) == 99);

    conn->SetTcpNoDelay(true);
    int nodelay = 0;
    socklen_t len = sizeof(nodelay);
    CHECK(::getsockopt(pair.server_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay,
                       &len) == 0);
    CHECK(nodelay == 1);

    conn->SetConnectionCallback([&](const te::net::TcpConnectionPtr& c) {
      conn_cb_count.fetch_add(1, std::memory_order_relaxed);
      if (c->Connected()) {
        saw_connected.store(true, std::memory_order_release);
      }
      if (c->Disconnected()) {
        saw_disconnected.store(true, std::memory_order_release);
      }
    });

    te::net::CountDownLatch established(1);
    loop->RunInLoop([&]() {
      conn->ConnectEstablished();
      established.CountDown();
    });
    established.Wait();

    CHECK(conn->Connected());
    CHECK(!conn->Disconnected());
    CHECK(conn->IsReading());
    CHECK(saw_connected.load(std::memory_order_acquire));

    te::net::CountDownLatch destroyed(1);
    loop->RunInLoop([&]() {
      conn->ConnectDestroyed();
      destroyed.CountDown();
    });
    destroyed.Wait();

    CHECK(!conn->Connected());
    CHECK(conn->Disconnected());
    CHECK(!conn->IsReading());
    CHECK(saw_disconnected.load(std::memory_order_acquire));
    CHECK(conn_cb_count.load(std::memory_order_relaxed) == 2);
  }

  WaitForLoopFence(loop);
  CHECK(weak_conn.expired());
  te::net::sockets::Close(pair.client_fd);
}

void TestLargePayloadBackpressure() {
  TcpPair pair = CreateLoopbackTcpPair();
  CHECK(pair.server_fd >= 0);

  // Use small socket buffers to guarantee partial writes and OutputBuffer usage.
  // Disable Nagle on both ends to avoid 40ms delayed-ACK stalls during drain.
  const int small_buf = 16 * 1024;
  ::setsockopt(pair.server_fd, SOL_SOCKET, SO_SNDBUF, &small_buf,
               sizeof(small_buf));
  ::setsockopt(pair.client_fd, SOL_SOCKET, SO_RCVBUF, &small_buf,
               sizeof(small_buf));
  const int one = 1;
  ::setsockopt(pair.client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  te::net::EventLoopThread loop_thread(nullptr, "tcpconn_bp");
  te::net::EventLoop* loop = loop_thread.StartLoop();

  constexpr size_t kChunk1 = 1536 * 1024;
  constexpr size_t kChunk2 = 512 * 1024;
  constexpr size_t kTotal = kChunk1 + kChunk2;

  std::string payload1(kChunk1, 'A');
  for (size_t i = 0; i < kChunk1; i += 4096) {
    payload1[i] = static_cast<char>('A' + (i / 4096) % 26);
  }
  std::string payload2(kChunk2, 'B');
  for (size_t i = 0; i < kChunk2; i += 4096) {
    payload2[i] = static_cast<char>('a' + (i / 4096) % 26);
  }

  te::net::CountDownLatch hwm_hit(1);
  te::net::CountDownLatch write_complete(1);
  std::atomic<int> hwm_count{0};
  std::atomic<size_t> hwm_bytes{0};
  std::atomic<int> wc_count{0};
  std::atomic<size_t> buffered_after_send{0};

  auto conn = std::make_shared<te::net::TcpConnection>(
      loop, "bp-conn", pair.server_fd, pair.local_addr, pair.peer_addr);
  conn->SetTcpNoDelay(true);
  conn->SetHighWaterMarkCallback(
      [&](const te::net::TcpConnectionPtr&, size_t len) {
        hwm_count.fetch_add(1, std::memory_order_relaxed);
        hwm_bytes.store(len, std::memory_order_release);
        hwm_hit.CountDown();
      },
      64 * 1024);
  conn->SetWriteCompleteCallback([&](const te::net::TcpConnectionPtr&) {
    wc_count.fetch_add(1, std::memory_order_relaxed);
    write_complete.CountDown();
  });

  te::net::CountDownLatch sent(1);
  loop->RunInLoop([&]() {
    conn->ConnectEstablished();
    conn->Send(payload1);
    // Sending a second chunk while already above high water mark must NOT
    // re-trigger HighWaterMarkCallback.
    conn->Send(payload2);
    buffered_after_send.store(conn->OutputBuffer()->ReadableBytes(),
                              std::memory_order_release);
    sent.CountDown();
  });
  sent.Wait();
  hwm_hit.Wait();

  CHECK(buffered_after_send.load(std::memory_order_acquire) >= 64 * 1024);
  CHECK(hwm_count.load(std::memory_order_relaxed) == 1);
  CHECK(hwm_bytes.load(std::memory_order_acquire) >= 64 * 1024);

  std::string received;
  CHECK(ReadExact(pair.client_fd, &received, kTotal));
  write_complete.Wait();

  CHECK(received.size() == kTotal);
  CHECK(received.compare(0, kChunk1, payload1) == 0);
  CHECK(received.compare(kChunk1, kChunk2, payload2) == 0);
  CHECK(hwm_count.load(std::memory_order_relaxed) == 1);
  CHECK(wc_count.load(std::memory_order_relaxed) == 1);

  te::net::CountDownLatch destroyed(1);
  loop->RunInLoop([&]() {
    CHECK(conn->OutputBuffer()->ReadableBytes() == 0);
    conn->ConnectDestroyed();
    destroyed.CountDown();
  });
  destroyed.Wait();
  te::net::sockets::Close(pair.client_fd);
}

void TestSendOverloadsAndBufferSwap() {
  TcpPair pair = CreateLoopbackTcpPair();
  CHECK(pair.server_fd >= 0);

  te::net::EventLoopThread loop_thread(nullptr, "tcpconn_send");
  te::net::EventLoop* loop = loop_thread.StartLoop();

  auto conn = std::make_shared<te::net::TcpConnection>(
      loop, "send-conn", pair.server_fd, pair.local_addr, pair.peer_addr);

  te::net::CountDownLatch established(1);
  loop->RunInLoop([&]() {
    conn->ConnectEstablished();
    established.CountDown();
  });
  established.Wait();

  // 1. Send(Buffer*) on loop thread empties buffer.
  const std::string msg1 = "inloop-buffer-msg;";
  te::net::CountDownLatch s1(1);
  loop->RunInLoop([&]() {
    te::net::Buffer buf(msg1.size() + 64);
    buf.Append(msg1);
    conn->Send(&buf);
    CHECK(buf.ReadableBytes() == 0);
    s1.CountDown();
  });
  s1.Wait();

  // 2. Send(Buffer*) cross-thread swaps ownership (O(1)) and empties caller buffer.
  const std::string msg2 = "xthread-buffer-swap-payload-0123456789;";
  {
    te::net::Buffer buf(msg2.size() + 64);
    buf.Append(msg2);
    conn->Send(&buf);
    CHECK(buf.ReadableBytes() == 0);
  }

  // 3. Send(const void*, size_t) cross-thread copies before returning.
  std::string msg3 = "xthread-raw-copy;";
  conn->Send(msg3.data(), msg3.size());
  std::fill(msg3.begin(), msg3.end(), 'Z');

  // 4. Send(std::string_view) cross-thread copies before returning.
  std::string msg4 = "xthread-sv-copy;";
  conn->Send(std::string_view(msg4));
  std::fill(msg4.begin(), msg4.end(), 'Y');

  // 5. Send empty payload is a safe no-op.
  conn->Send(nullptr, 0);
  conn->Send(std::string_view{});
  te::net::Buffer empty_buf;
  conn->Send(&empty_buf);

  const std::string expected =
      msg1 + msg2 + "xthread-raw-copy;" + "xthread-sv-copy;";
  std::string received;
  CHECK(ReadExact(pair.client_fd, &received, expected.size()));
  CHECK(received == expected);

  te::net::CountDownLatch destroyed(1);
  loop->RunInLoop([&]() {
    conn->ConnectDestroyed();
    destroyed.CountDown();
  });
  destroyed.Wait();
  te::net::sockets::Close(pair.client_fd);
}

void TestStartStopReadFlowControl() {
  TcpPair pair = CreateLoopbackTcpPair();
  CHECK(pair.server_fd >= 0);

  te::net::EventLoopThread loop_thread(nullptr, "tcpconn_fc");
  te::net::EventLoop* loop = loop_thread.StartLoop();

  std::mutex mu;
  std::string received;
  std::atomic<int> msg_calls{0};
  te::net::CountDownLatch got_data(1);

  auto conn = std::make_shared<te::net::TcpConnection>(
      loop, "fc-conn", pair.server_fd, pair.local_addr, pair.peer_addr);
  conn->SetMessageCallback([&](const te::net::TcpConnectionPtr&,
                               te::net::Buffer* buf, te::net::Timestamp) {
    msg_calls.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(mu);
    received.append(buf->RetrieveAllAsString());
    if (received.size() >= 11) {
      got_data.CountDown();
    }
  });

  te::net::CountDownLatch established(1);
  loop->RunInLoop([&]() {
    conn->ConnectEstablished();
    established.CountDown();
  });
  established.Wait();

  conn->StopRead();
  WaitForLoopFence(loop);
  CHECK(!conn->IsReading());

  const std::string payload = "hello world";
  CHECK(WriteAll(pair.client_fd, payload.data(), payload.size()));

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  WaitForLoopFence(loop);
  CHECK(msg_calls.load(std::memory_order_relaxed) == 0);

  conn->StartRead();
  got_data.Wait();
  CHECK(conn->IsReading());
  {
    std::lock_guard<std::mutex> lock(mu);
    CHECK(received == payload);
  }

  te::net::CountDownLatch destroyed(1);
  loop->RunInLoop([&]() {
    conn->ConnectDestroyed();
    destroyed.CountDown();
  });
  destroyed.Wait();
  te::net::sockets::Close(pair.client_fd);
}

void TestCrossThreadSendAndHalfCloseShutdown() {
  TcpPair pair = CreateLoopbackTcpPair();
  CHECK(pair.server_fd >= 0);

  const int small_buf = 16 * 1024;
  ::setsockopt(pair.server_fd, SOL_SOCKET, SO_SNDBUF, &small_buf,
               sizeof(small_buf));
  ::setsockopt(pair.client_fd, SOL_SOCKET, SO_RCVBUF, &small_buf,
               sizeof(small_buf));
  const int one = 1;
  ::setsockopt(pair.client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  te::net::EventLoopThread loop_thread(nullptr, "tcpconn_shut");
  te::net::EventLoop* loop = loop_thread.StartLoop();

  te::net::CountDownLatch got_peer_reply(1);
  te::net::CountDownLatch closed(1);
  std::string peer_reply;

  auto conn = std::make_shared<te::net::TcpConnection>(
      loop, "shut-conn", pair.server_fd, pair.local_addr, pair.peer_addr);
  conn->SetTcpNoDelay(true);
  conn->SetMessageCallback([&](const te::net::TcpConnectionPtr&,
                               te::net::Buffer* buf, te::net::Timestamp) {
    peer_reply.append(buf->RetrieveAllAsString());
    if (peer_reply == "after-half-close") {
      got_peer_reply.CountDown();
    }
  });
  conn->SetCloseCallback([&](const te::net::TcpConnectionPtr& c) {
    c->ConnectDestroyed();
    closed.CountDown();
  });

  te::net::CountDownLatch established(1);
  loop->RunInLoop([&]() {
    conn->ConnectEstablished();
    established.CountDown();
  });
  established.Wait();

  constexpr int kThreads = 4;
  constexpr size_t kPerThreadBytes = 64 * 1024;
  std::vector<std::thread> senders;
  senders.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    senders.emplace_back([conn, i]() {
      const std::string chunk(kPerThreadBytes, static_cast<char>('0' + i));
      conn->Send(chunk);
    });
  }
  for (std::thread& t : senders) {
    t.join();
  }

  // Request half-close while queued data may still be flushing.
  conn->Shutdown();
  WaitForLoopFence(loop);
  CHECK(!conn->Connected());
  CHECK(!conn->Disconnected());

  // Sending after Shutdown must be ignored.
  conn->Send("should-not-arrive");

  std::string received;
  CHECK(ReadUntilEof(pair.client_fd, &received));
  CHECK(received.size() == kThreads * kPerThreadBytes);
  for (int i = 0; i < kThreads; ++i) {
    const char ch = static_cast<char>('0' + i);
    CHECK(static_cast<size_t>(std::count(received.begin(), received.end(),
                                         ch)) == kPerThreadBytes);
  }

  // Verify half-close: peer can still send data to server after EOF.
  const std::string reply = "after-half-close";
  CHECK(WriteAll(pair.client_fd, reply.data(), reply.size()));
  got_peer_reply.Wait();

  // Now peer closes its write side -> server receives EOF and closes.
  te::net::sockets::Close(pair.client_fd);
  closed.Wait();
  CHECK(conn->Disconnected());
}

void TestForceCloseFromMessageCallbackAndExternalThread() {
  // Case 1: ForceClose inside MessageCallback.
  {
    TcpPair pair = CreateLoopbackTcpPair();
    te::net::EventLoopThread loop_thread(nullptr, "tcpconn_fc1");
    te::net::EventLoop* loop = loop_thread.StartLoop();

    te::net::CountDownLatch closed(1);
    auto conn = std::make_shared<te::net::TcpConnection>(
        loop, "force-cb", pair.server_fd, pair.local_addr, pair.peer_addr);
    conn->SetMessageCallback([](const te::net::TcpConnectionPtr& c,
                                te::net::Buffer* buf, te::net::Timestamp) {
      buf->RetrieveAll();
      c->ForceClose();
    });
    conn->SetCloseCallback([&](const te::net::TcpConnectionPtr& c) {
      c->ConnectDestroyed();
      closed.CountDown();
    });

    te::net::CountDownLatch established(1);
    loop->RunInLoop([&]() {
      conn->ConnectEstablished();
      established.CountDown();
    });
    established.Wait();

    CHECK(WriteAll(pair.client_fd, "bye", 3));
    closed.Wait();
    CHECK(conn->Disconnected());
    // Release last shared_ptr so Socket dtor closes server_fd and peer sees EOF.
    conn.reset();
    WaitForLoopFence(loop);

    std::string eof_check;
    CHECK(ReadUntilEof(pair.client_fd, &eof_check));
    CHECK(eof_check.empty());
    te::net::sockets::Close(pair.client_fd);
  }

  // Case 2: ForceClose from another thread.
  {
    TcpPair pair = CreateLoopbackTcpPair();
    te::net::EventLoopThread loop_thread(nullptr, "tcpconn_fc2");
    te::net::EventLoop* loop = loop_thread.StartLoop();

    te::net::CountDownLatch closed(1);
    auto conn = std::make_shared<te::net::TcpConnection>(
        loop, "force-ext", pair.server_fd, pair.local_addr, pair.peer_addr);
    conn->SetCloseCallback([&](const te::net::TcpConnectionPtr& c) {
      c->ConnectDestroyed();
      closed.CountDown();
    });

    te::net::CountDownLatch established(1);
    loop->RunInLoop([&]() {
      conn->ConnectEstablished();
      established.CountDown();
    });
    established.Wait();

    conn->ForceClose();
    closed.Wait();
    CHECK(conn->Disconnected());
    // Release last shared_ptr so Socket dtor closes server_fd and peer sees EOF.
    conn.reset();
    WaitForLoopFence(loop);

    std::string eof_check;
    CHECK(ReadUntilEof(pair.client_fd, &eof_check));
    CHECK(eof_check.empty());
    te::net::sockets::Close(pair.client_fd);
  }
}

void TestForceCloseWithDelay() {
  // Case A: timer fires and closes connection.
  {
    TcpPair pair = CreateLoopbackTcpPair();
    te::net::EventLoopThread loop_thread(nullptr, "tcpconn_fcd1");
    te::net::EventLoop* loop = loop_thread.StartLoop();

    te::net::CountDownLatch closed(1);
    auto conn = std::make_shared<te::net::TcpConnection>(
        loop, "delay-fire", pair.server_fd, pair.local_addr, pair.peer_addr);
    conn->SetCloseCallback([&](const te::net::TcpConnectionPtr& c) {
      c->ConnectDestroyed();
      closed.CountDown();
    });

    te::net::CountDownLatch established(1);
    loop->RunInLoop([&]() {
      conn->ConnectEstablished();
      established.CountDown();
    });
    established.Wait();

    const auto start = std::chrono::steady_clock::now();
    conn->ForceCloseWithDelay(0.06);
    closed.Wait();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count();
    CHECK(elapsed_ms >= 30);
    CHECK(conn->Disconnected());
    te::net::sockets::Close(pair.client_fd);
  }

  // Case B: connection dies before delay elapses; WeakCallback safely no-ops.
  {
    TcpPair pair = CreateLoopbackTcpPair();
    te::net::EventLoopThread loop_thread(nullptr, "tcpconn_fcd2");
    te::net::EventLoop* loop = loop_thread.StartLoop();

    std::weak_ptr<te::net::TcpConnection> weak_conn;
    te::net::CountDownLatch closed(1);
    te::net::TcpConnectionPtr holder;
    std::mutex mu;

    {
      auto conn = std::make_shared<te::net::TcpConnection>(
          loop, "delay-expire", pair.server_fd, pair.local_addr, pair.peer_addr);
      weak_conn = conn;
      conn->SetCloseCallback([&](const te::net::TcpConnectionPtr& c) {
        c->ConnectDestroyed();
        {
          std::lock_guard<std::mutex> lock(mu);
          holder.reset();
        }
        closed.CountDown();
      });

      te::net::CountDownLatch established(1);
      loop->RunInLoop([&]() {
        holder = conn;
        conn->ConnectEstablished();
        established.CountDown();
      });
      established.Wait();

      conn->ForceCloseWithDelay(0.15);
    }

    // Peer closes immediately so connection destroys before 150ms timer fires.
    te::net::sockets::Close(pair.client_fd);
    closed.Wait();
    WaitForLoopFence(loop);
    CHECK(weak_conn.expired());

    // Wait past the scheduled timer deadline; must not crash or UAF.
    std::this_thread::sleep_for(std::chrono::milliseconds(220));
    WaitForLoopFence(loop);
  }
}

void TestAbruptPeerDisconnectEofAndRst() {
  // Case A: clean EOF.
  {
    TcpPair pair = CreateLoopbackTcpPair();
    te::net::EventLoopThread loop_thread(nullptr, "tcpconn_eof");
    te::net::EventLoop* loop = loop_thread.StartLoop();

    std::weak_ptr<te::net::TcpConnection> weak_conn;
    te::net::CountDownLatch closed(1);

    {
      auto conn = std::make_shared<te::net::TcpConnection>(
          loop, "eof-conn", pair.server_fd, pair.local_addr, pair.peer_addr);
      weak_conn = conn;
      conn->SetCloseCallback([&](const te::net::TcpConnectionPtr& c) {
        c->ConnectDestroyed();
        closed.CountDown();
      });

      te::net::CountDownLatch established(1);
      loop->RunInLoop([&]() {
        conn->ConnectEstablished();
        established.CountDown();
      });
      established.Wait();

      te::net::sockets::Close(pair.client_fd);
      closed.Wait();
      CHECK(conn->Disconnected());
    }

    WaitForLoopFence(loop);
    CHECK(weak_conn.expired());
  }

  // Case B: abrupt RST via SO_LINGER {1, 0}.
  {
    TcpPair pair = CreateLoopbackTcpPair();
    te::net::EventLoopThread loop_thread(nullptr, "tcpconn_rst");
    te::net::EventLoop* loop = loop_thread.StartLoop();

    std::weak_ptr<te::net::TcpConnection> weak_conn;
    te::net::CountDownLatch closed(1);

    {
      auto conn = std::make_shared<te::net::TcpConnection>(
          loop, "rst-conn", pair.server_fd, pair.local_addr, pair.peer_addr);
      weak_conn = conn;
      conn->SetCloseCallback([&](const te::net::TcpConnectionPtr& c) {
        c->ConnectDestroyed();
        closed.CountDown();
      });

      te::net::CountDownLatch established(1);
      loop->RunInLoop([&]() {
        conn->ConnectEstablished();
        established.CountDown();
      });
      established.Wait();

      struct linger lg {};
      lg.l_onoff = 1;
      lg.l_linger = 0;
      CHECK(::setsockopt(pair.client_fd, SOL_SOCKET, SO_LINGER, &lg,
                         sizeof(lg)) == 0);
      te::net::sockets::Close(pair.client_fd);
      closed.Wait();
      CHECK(conn->Disconnected());
    }

    WaitForLoopFence(loop);
    CHECK(weak_conn.expired());
  }
}

void TestConcurrentOperationsStress() {
  for (int iter = 0; iter < 10; ++iter) {
    TcpPair pair = CreateLoopbackTcpPair();
    te::net::EventLoopThread loop_thread(nullptr, "tcpconn_stress");
    te::net::EventLoop* loop = loop_thread.StartLoop();

    te::net::CountDownLatch closed(1);
    auto conn = std::make_shared<te::net::TcpConnection>(
        loop, "stress-conn", pair.server_fd, pair.local_addr, pair.peer_addr);
    conn->SetCloseCallback([&](const te::net::TcpConnectionPtr& c) {
      c->ConnectDestroyed();
      closed.CountDown();
    });

    te::net::CountDownLatch established(1);
    loop->RunInLoop([&]() {
      conn->ConnectEstablished();
      established.CountDown();
    });
    established.Wait();

    std::vector<std::thread> workers;
    workers.emplace_back([conn]() {
      for (int i = 0; i < 50; ++i) {
        conn->Send("msg");
        (void)conn->Connected();
        (void)conn->Disconnected();
      }
    });
    workers.emplace_back([conn]() {
      for (int i = 0; i < 20; ++i) {
        conn->StopRead();
        conn->StartRead();
        (void)conn->IsReading();
      }
    });
    te::net::Buffer stress_buf;
    stress_buf.Append("buf-data");
    workers.emplace_back([conn, stress_buf]() mutable {
      conn->Send(&stress_buf);
      conn->Shutdown();
      conn->ForceClose();
    });

    for (std::thread& t : workers) {
      t.join();
    }
    closed.Wait();
    CHECK(conn->Disconnected());
    te::net::sockets::Close(pair.client_fd);
  }
}

}  // namespace

int main() {
  te::net::SetLogLevel(te::net::Logger::kWarn);

  TestLifecycleAndContext();
  TestLargePayloadBackpressure();
  TestSendOverloadsAndBufferSwap();
  TestStartStopReadFlowControl();
  TestCrossThreadSendAndHalfCloseShutdown();
  TestForceCloseFromMessageCallbackAndExternalThread();
  TestForceCloseWithDelay();
  TestAbruptPeerDisconnectEofAndRst();
  TestConcurrentOperationsStress();

  if (failures.load(std::memory_order_relaxed) != 0) {
    std::cerr << failures.load(std::memory_order_relaxed)
              << " check(s) failed\n";
    return 1;
  }
  return 0;
}
