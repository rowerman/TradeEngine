#include "te/net/tcp_server.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/current_thread.h"
#include "te/net/base/logging.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/event_loop_thread_pool.h"
#include "te/net/inet_address.h"
#include "te/net/sockets_ops.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <set>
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

static_assert(!std::is_copy_constructible_v<te::net::TcpServer>);
static_assert(!std::is_copy_assignable_v<te::net::TcpServer>);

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
  char buf[4096];
  while (out->size() < len) {
    const size_t want = std::min(sizeof(buf), len - out->size());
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

int ConnectLoopback(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (fd < 0) {
    return -1;
  }
  te::net::InetAddress addr("127.0.0.1", port, false);
  if (te::net::sockets::Connect(fd, addr.GetSockAddr()) != 0) {
    te::net::sockets::Close(fd);
    return -1;
  }
  return fd;
}

void TestEchoServer(int num_threads, int num_clients) {
  te::net::EventLoop loop;
  const int base_tid = te::net::current_thread::Tid();

  te::net::InetAddress listen_addr(0, true, false);
  te::net::TcpServer server(&loop, listen_addr, "EchoServer",
                            te::net::TcpServer::kNoReusePort);
  server.SetThreadNum(num_threads);

  std::mutex init_mu;
  std::set<int> init_tids;
  std::atomic<int> init_count{0};
  server.SetThreadInitCallback([&](te::net::EventLoop*) {
    init_count.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(init_mu);
    init_tids.insert(te::net::current_thread::Tid());
  });

  std::atomic<int> connected_count{0};
  std::atomic<int> disconnected_count{0};
  std::mutex conn_tid_mu;
  std::set<int> conn_loop_tids;
  uint16_t listen_port = 0;

  server.SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      CHECK(conn->LocalAddress().Port() == listen_port);
      CHECK(conn->PeerAddress().Valid());
      connected_count.fetch_add(1, std::memory_order_relaxed);
      std::lock_guard<std::mutex> lock(conn_tid_mu);
      conn_loop_tids.insert(te::net::current_thread::Tid());
    } else if (conn->Disconnected()) {
      disconnected_count.fetch_add(1, std::memory_order_relaxed);
    }
  });

  server.SetMessageCallback([](const te::net::TcpConnectionPtr& conn,
                               te::net::Buffer* buf, te::net::Timestamp) {
    conn->Send(buf);
  });

  int saved_errno = -1;
  CHECK(server.Start(&saved_errno));
  CHECK(saved_errno == 0);

  // Idempotent second Start().
  int second_errno = -1;
  CHECK(server.Start(&second_errno));
  CHECK(second_errno == 0);

  const te::net::InetAddress local = server.LocalAddress();
  CHECK(local.Valid());
  listen_port = local.Port();
  CHECK(listen_port > 0);
  CHECK(server.Name() == "EchoServer");
  CHECK(server.GetLoop() == &loop);
  CHECK(!server.IpPort().empty());
  CHECK(server.ThreadPool() != nullptr);
  CHECK(server.ThreadPool()->Started());

  const int expected_threads = num_threads > 0 ? num_threads : 1;
  CHECK(init_count.load(std::memory_order_relaxed) == expected_threads);
  {
    std::lock_guard<std::mutex> lock(init_mu);
    CHECK(static_cast<int>(init_tids.size()) == expected_threads);
    if (num_threads > 0) {
      CHECK(init_tids.count(base_tid) == 0);
    } else {
      CHECK(init_tids.count(base_tid) == 1);
    }
  }

  // Calling SetThreadNum after Start() is ignored.
  server.SetThreadNum(8);

  std::atomic<int> clients_ok{0};
  std::vector<std::thread> clients;
  clients.reserve(static_cast<size_t>(num_clients));
  for (int i = 0; i < num_clients; ++i) {
    clients.emplace_back([&, i]() {
      const int fd = ConnectLoopback(listen_port);
      if (fd < 0) {
        CHECK(false);
        return;
      }
      bool ok = true;
      for (int m = 0; m < 5; ++m) {
        const std::string payload =
            "client-" + std::to_string(i) + "-msg-" + std::to_string(m) + ":" +
            std::string(static_cast<size_t>(16 * (m + 1)),
                        static_cast<char>('a' + ((i + m) % 26)));
        if (!WriteAll(fd, payload.data(), payload.size())) {
          ok = false;
          break;
        }
        std::string echoed;
        if (!ReadExact(fd, &echoed, payload.size()) || echoed != payload) {
          ok = false;
          break;
        }
      }
      te::net::sockets::Close(fd);
      if (ok) {
        clients_ok.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  const auto check_timer = loop.RunEvery(0.01, [&]() {
    if (disconnected_count.load(std::memory_order_relaxed) == num_clients) {
      loop.Quit();
    }
  });
  const auto timeout_timer = loop.RunAfter(10.0, [&]() { loop.Quit(); });

  loop.Loop();
  loop.Cancel(check_timer);
  loop.Cancel(timeout_timer);

  for (auto& t : clients) {
    t.join();
  }

  CHECK(clients_ok.load(std::memory_order_relaxed) == num_clients);
  CHECK(connected_count.load(std::memory_order_relaxed) == num_clients);
  CHECK(disconnected_count.load(std::memory_order_relaxed) == num_clients);
  {
    std::lock_guard<std::mutex> lock(conn_tid_mu);
    CHECK(static_cast<int>(conn_loop_tids.size()) == expected_threads);
  }
}

void TestStartConflictNonFatal() {
  te::net::EventLoop loop;
  te::net::TcpServer primary(&loop, te::net::InetAddress(0, true, false),
                             "Primary");
  int err1 = -1;
  CHECK(primary.Start(&err1));
  CHECK(err1 == 0);
  const uint16_t port = primary.LocalAddress().Port();
  CHECK(port > 0);

  te::net::TcpServer conflict(&loop, te::net::InetAddress(port, true, false),
                              "Conflict");
  conflict.SetThreadNum(2);
  std::atomic<int> init_called{0};
  conflict.SetThreadInitCallback([&](te::net::EventLoop*) {
    init_called.fetch_add(1, std::memory_order_relaxed);
  });

  int err2 = 0;
  CHECK(!conflict.Start(&err2));
  CHECK(err2 == EADDRINUSE);
  CHECK(init_called.load(std::memory_order_relaxed) == 0);
  CHECK(!conflict.ThreadPool()->Started());
}

void TestTeardownWithActiveConnections(int num_threads) {
  te::net::EventLoop loop;
  constexpr int kNumClients = 8;

  std::atomic<int> connected_count{0};
  std::atomic<int> disconnected_count{0};
  std::atomic<int> echoed_count{0};
  std::vector<int> client_fds;

  {
    te::net::TcpServer server(&loop, te::net::InetAddress(0, true, false),
                              "TeardownServer",
                              te::net::TcpServer::kReusePort);
    server.SetThreadNum(num_threads);
    server.SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
      if (conn->Connected()) {
        connected_count.fetch_add(1, std::memory_order_relaxed);
      } else if (conn->Disconnected()) {
        disconnected_count.fetch_add(1, std::memory_order_relaxed);
      }
    });
    server.SetMessageCallback([](const te::net::TcpConnectionPtr& conn,
                                 te::net::Buffer* buf, te::net::Timestamp) {
      conn->Send(buf);
    });

    int saved_errno = -1;
    CHECK(server.Start(&saved_errno));
    CHECK(saved_errno == 0);
    const uint16_t port = server.LocalAddress().Port();
    CHECK(port > 0);

    std::mutex fds_mu;
    std::vector<std::thread> connectors;
    for (int i = 0; i < kNumClients; ++i) {
      connectors.emplace_back([&, i]() {
        const int fd = ConnectLoopback(port);
        CHECK(fd >= 0);
        if (fd < 0) {
          return;
        }
        const std::string msg = "stay-open-" + std::to_string(i);
        std::string echoed;
        if (WriteAll(fd, msg.data(), msg.size()) &&
            ReadExact(fd, &echoed, msg.size()) && echoed == msg) {
          echoed_count.fetch_add(1, std::memory_order_relaxed);
        }
        std::lock_guard<std::mutex> lock(fds_mu);
        client_fds.push_back(fd);
      });
    }

    const auto check_timer = loop.RunEvery(0.01, [&]() {
      if (connected_count.load(std::memory_order_relaxed) == kNumClients &&
          echoed_count.load(std::memory_order_relaxed) == kNumClients) {
        loop.Quit();
      }
    });
    const auto timeout_timer = loop.RunAfter(10.0, [&]() { loop.Quit(); });

    loop.Loop();
    loop.Cancel(check_timer);
    loop.Cancel(timeout_timer);

    for (auto& t : connectors) {
      t.join();
    }

    CHECK(connected_count.load(std::memory_order_relaxed) == kNumClients);
    CHECK(echoed_count.load(std::memory_order_relaxed) == kNumClients);
    CHECK(disconnected_count.load(std::memory_order_relaxed) == 0);
  }  // server destructs here while all clients are still open.

  CHECK(disconnected_count.load(std::memory_order_relaxed) == kNumClients);

  for (int fd : client_fds) {
    te::net::sockets::Close(fd);
  }
}

void TestCrossThreadStart() {
  te::net::EventLoopThread loop_thread(te::net::ThreadInitCallback(),
                                       "ServerBase");
  te::net::EventLoop* loop = loop_thread.StartLoop();
  CHECK(loop != nullptr);

  std::unique_ptr<te::net::TcpServer> server;
  te::net::CountDownLatch create_latch(1);
  loop->RunInLoop([&]() {
    server = std::make_unique<te::net::TcpServer>(
        loop, te::net::InetAddress(0, true, false), "CrossThreadServer");
    server->SetThreadNum(2);
    server->SetMessageCallback([](const te::net::TcpConnectionPtr& conn,
                                  te::net::Buffer* buf, te::net::Timestamp) {
      conn->Send(buf);
    });
    create_latch.CountDown();
  });
  create_latch.Wait();

  int saved_errno = -1;
  CHECK(server->Start(&saved_errno));
  CHECK(saved_errno == 0);
  const uint16_t port = server->LocalAddress().Port();
  CHECK(port > 0);

  const int fd = ConnectLoopback(port);
  CHECK(fd >= 0);
  if (fd >= 0) {
    const std::string msg = "hello-cross-thread";
    std::string echoed;
    CHECK(WriteAll(fd, msg.data(), msg.size()));
    CHECK(ReadExact(fd, &echoed, msg.size()));
    CHECK(echoed == msg);
    te::net::sockets::Close(fd);
  }

  te::net::CountDownLatch destroy_latch(1);
  loop->RunInLoop([&]() {
    server.reset();
    destroy_latch.CountDown();
  });
  destroy_latch.Wait();
}

void TestTeardownDuringConcurrentDisconnects() {
  for (int iter = 0; iter < 5; ++iter) {
    te::net::EventLoop loop;
    constexpr int kClients = 8;
    std::atomic<int> connected{0};
    std::vector<std::thread> clients;

    {
      te::net::TcpServer server(&loop, te::net::InetAddress(0, true, false),
                                "RaceTeardown");
      server.SetThreadNum(4);
      server.SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
        if (conn->Connected()) {
          connected.fetch_add(1, std::memory_order_relaxed);
        }
      });
      server.SetMessageCallback([](const te::net::TcpConnectionPtr& conn,
                                   te::net::Buffer* buf, te::net::Timestamp) {
        conn->Send(buf);
      });

      int err = -1;
      CHECK(server.Start(&err));
      CHECK(err == 0);
      const uint16_t port = server.LocalAddress().Port();
      CHECK(port > 0);

      for (int i = 0; i < kClients; ++i) {
        clients.emplace_back([port, i]() {
          const int fd = ConnectLoopback(port);
          if (fd >= 0) {
            const std::string msg = "bye-" + std::to_string(i);
            (void)WriteAll(fd, msg.data(), msg.size());
            te::net::sockets::Close(fd);
          }
        });
      }

      const auto check_timer = loop.RunEvery(0.002, [&]() {
        if (connected.load(std::memory_order_relaxed) > 0) {
          loop.Quit();
        }
      });
      const auto timeout_timer = loop.RunAfter(5.0, [&]() { loop.Quit(); });
      loop.Loop();
      loop.Cancel(check_timer);
      loop.Cancel(timeout_timer);
    }  // Destructs while clients may be mid-disconnect / RemoveConnectionInLoop.

    for (auto& t : clients) {
      t.join();
    }
  }
}

void TestTeardownAfterExternalWorkerQuit() {
  te::net::EventLoop loop;
  std::atomic<int> connected{0};
  int client_fd = -1;

  {
    te::net::TcpServer server(&loop, te::net::InetAddress(0, true, false),
                              "ExternalQuit");
    server.SetThreadNum(2);
    server.SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
      if (conn->Connected()) {
        connected.fetch_add(1, std::memory_order_relaxed);
      }
    });

    int err = -1;
    CHECK(server.Start(&err));
    CHECK(err == 0);
    const uint16_t port = server.LocalAddress().Port();
    CHECK(port > 0);

    std::thread connector([&]() { client_fd = ConnectLoopback(port); });
    const auto check_timer = loop.RunEvery(0.005, [&]() {
      if (connected.load(std::memory_order_relaxed) == 1) {
        loop.Quit();
      }
    });
    const auto timeout_timer = loop.RunAfter(5.0, [&]() { loop.Quit(); });
    loop.Loop();
    loop.Cancel(check_timer);
    loop.Cancel(timeout_timer);
    connector.join();

    // Simulate worker loops stopped externally before ~TcpServer() runs.
    for (te::net::EventLoop* worker : server.ThreadPool()->GetAllLoops()) {
      worker->Quit();
    }
  }  // Must not deadlock or crash.

  if (client_fd >= 0) {
    te::net::sockets::Close(client_fd);
  }
}

}  // namespace

int main() {
  te::net::Logger::SetLogLevel(te::net::Logger::kWarn);

  TestEchoServer(0, 20);
  TestEchoServer(4, 20);
  TestStartConflictNonFatal();
  TestTeardownWithActiveConnections(0);
  TestTeardownWithActiveConnections(4);
  TestCrossThreadStart();
  TestTeardownDuringConcurrentDisconnects();
  TestTeardownAfterExternalWorkerQuit();

  if (failures.load(std::memory_order_relaxed) != 0) {
    std::cerr << "tcp_server_test failed with "
              << failures.load(std::memory_order_relaxed) << " error(s)\n";
    return 1;
  }
  std::cout << "tcp_server_test passed\n";
  return 0;
}
