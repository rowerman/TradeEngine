#include "te/net/tcp_client.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/logging.h"
#include "te/net/buffer.h"
#include "te/net/connector.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/sockets_ops.h"
#include "te/net/tcp_server.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>

namespace {

std::atomic<int> failures{0};

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

static_assert(!std::is_copy_constructible_v<te::net::Connector>);
static_assert(!std::is_copy_assignable_v<te::net::Connector>);
static_assert(!std::is_copy_constructible_v<te::net::TcpClient>);
static_assert(!std::is_copy_assignable_v<te::net::TcpClient>);

template <typename Pred>
bool WaitUntil(Pred pred, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

uint16_t ReserveUnusedPort() {
  te::net::EventLoopThread server_thread(nullptr, "PortProbe");
  te::net::EventLoop* loop = server_thread.StartLoop();
  uint16_t port = 0;
  te::net::CountDownLatch done(1);
  loop->RunInLoop([&]() {
    te::net::TcpServer probe(loop, te::net::InetAddress(0, true, false),
                             "Probe");
    CHECK(probe.Start());
    port = probe.LocalAddress().Port();
    done.CountDown();
  });
  done.Wait();
  return port;
}

std::unique_ptr<te::net::TcpServer> StartEchoServer(
    te::net::EventLoop* loop, uint16_t port,
    std::atomic<int>* server_connected = nullptr,
    std::atomic<int>* server_disconnected = nullptr) {
  std::unique_ptr<te::net::TcpServer> server;
  te::net::CountDownLatch started(1);
  loop->RunInLoop([&]() {
    server = std::make_unique<te::net::TcpServer>(
        loop, te::net::InetAddress(port, true, false), "EchoServer");
    server->SetConnectionCallback(
        [server_connected, server_disconnected](
            const te::net::TcpConnectionPtr& conn) {
          if (conn->Connected()) {
            if (server_connected) {
              server_connected->fetch_add(1, std::memory_order_relaxed);
            }
          } else {
            if (server_disconnected) {
              server_disconnected->fetch_add(1, std::memory_order_relaxed);
            }
          }
        });
    server->SetMessageCallback([](const te::net::TcpConnectionPtr& conn,
                                  te::net::Buffer* buf, te::net::Timestamp) {
      conn->Send(buf);
    });
    CHECK(server->Start());
    started.CountDown();
  });
  started.Wait();
  return server;
}

void DestroyServerInLoop(te::net::EventLoop* loop,
                         std::unique_ptr<te::net::TcpServer> server) {
  te::net::CountDownLatch done(1);
  loop->RunInLoop([&]() {
    server.reset();
    done.CountDown();
  });
  done.Wait();
}

void TestBasicEchoRoundTrip() {
  te::net::EventLoopThread server_thread(nullptr, "SrvLoop");
  te::net::EventLoopThread client_thread(nullptr, "CliLoop");
  te::net::EventLoop* srv_loop = server_thread.StartLoop();
  te::net::EventLoop* cli_loop = client_thread.StartLoop();

  std::atomic<int> srv_conn{0};
  std::atomic<int> srv_disc{0};
  auto server = StartEchoServer(srv_loop, 0, &srv_conn, &srv_disc);
  const uint16_t port = server->LocalAddress().Port();
  CHECK(port > 0);

  te::net::InetAddress server_addr("127.0.0.1", port, false);
  te::net::TcpClient client(cli_loop, server_addr, "EchoClient");
  CHECK(!client.Retry());
  CHECK(client.Name() == "EchoClient");
  CHECK(client.GetLoop() == cli_loop);

  std::atomic<int> cli_conn{0};
  std::atomic<int> cli_disc{0};
  std::mutex recv_mu;
  std::string received;

  client.SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      cli_conn.fetch_add(1, std::memory_order_relaxed);
    } else {
      cli_disc.fetch_add(1, std::memory_order_relaxed);
    }
  });
  client.SetMessageCallback([&](const te::net::TcpConnectionPtr&,
                                te::net::Buffer* buf, te::net::Timestamp) {
    std::lock_guard<std::mutex> lock(recv_mu);
    received.append(buf->RetrieveAllAsString());
  });

  client.Connect();
  CHECK(WaitUntil([&]() { return cli_conn.load() == 1; },
                  std::chrono::milliseconds(2000)));
  auto conn = client.Connection();
  CHECK(conn != nullptr);
  if (conn) {
    CHECK(conn->Connected());
    conn->Send("hello ");
    conn->Send("world!");
  }
  CHECK(WaitUntil(
      [&]() {
        std::lock_guard<std::mutex> lock(recv_mu);
        return received == "hello world!";
      },
      std::chrono::milliseconds(2000)));
  conn.reset();

  client.Disconnect();
  CHECK(WaitUntil(
      [&]() { return cli_disc.load() == 1 && srv_disc.load() == 1; },
      std::chrono::milliseconds(2000)));
  CHECK(srv_conn.load() == 1);
  CHECK(client.Connection() == nullptr);

  DestroyServerInLoop(srv_loop, std::move(server));
}

void TestAutoReconnectFromClosedPort() {
  const uint16_t port = ReserveUnusedPort();
  CHECK(port > 0);

  te::net::EventLoopThread server_thread(nullptr, "SrvLoop2");
  te::net::EventLoopThread client_thread(nullptr, "CliLoop2");
  te::net::EventLoop* srv_loop = server_thread.StartLoop();
  te::net::EventLoop* cli_loop = client_thread.StartLoop();

  te::net::TcpClient client(cli_loop,
                            te::net::InetAddress("127.0.0.1", port, false),
                            "RetryClient");
  client.EnableRetry();
  CHECK(client.Retry());

  std::atomic<int> cli_conn{0};
  std::atomic<int> cli_disc{0};
  std::mutex recv_mu;
  std::string received;

  client.SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      cli_conn.fetch_add(1, std::memory_order_relaxed);
    } else {
      cli_disc.fetch_add(1, std::memory_order_relaxed);
    }
  });
  client.SetMessageCallback([&](const te::net::TcpConnectionPtr&,
                                te::net::Buffer* buf, te::net::Timestamp) {
    std::lock_guard<std::mutex> lock(recv_mu);
    received.append(buf->RetrieveAllAsString());
  });

  // Start while the port is closed so initial connect triggers Retry (500ms).
  client.Connect();
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  CHECK(cli_conn.load() == 0);

  // Now bring up the server on the same port.
  auto server = StartEchoServer(srv_loop, port);
  CHECK(WaitUntil([&]() { return cli_conn.load() == 1; },
                  std::chrono::milliseconds(4000)));

  auto conn = client.Connection();
  CHECK(conn != nullptr);
  if (conn) {
    conn->Send("reconnected");
  }
  CHECK(WaitUntil(
      [&]() {
        std::lock_guard<std::mutex> lock(recv_mu);
        return received == "reconnected";
      },
      std::chrono::milliseconds(2000)));
  conn.reset();

  client.Disconnect();
  CHECK(WaitUntil([&]() { return cli_disc.load() == 1; },
                  std::chrono::milliseconds(2000)));

  DestroyServerInLoop(srv_loop, std::move(server));
}

void TestServerRestartAutoReconnect() {
  te::net::EventLoopThread server_thread(nullptr, "SrvLoop3");
  te::net::EventLoopThread client_thread(nullptr, "CliLoop3");
  te::net::EventLoop* srv_loop = server_thread.StartLoop();
  te::net::EventLoop* cli_loop = client_thread.StartLoop();

  auto server = StartEchoServer(srv_loop, 0);
  const uint16_t port = server->LocalAddress().Port();
  CHECK(port > 0);

  te::net::TcpClient client(cli_loop,
                            te::net::InetAddress("127.0.0.1", port, false),
                            "RestartClient");
  client.EnableRetry();

  std::atomic<int> cli_conn{0};
  std::atomic<int> cli_disc{0};
  std::mutex recv_mu;
  std::string received;

  client.SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      cli_conn.fetch_add(1, std::memory_order_relaxed);
    } else {
      cli_disc.fetch_add(1, std::memory_order_relaxed);
    }
  });
  client.SetMessageCallback([&](const te::net::TcpConnectionPtr&,
                                te::net::Buffer* buf, te::net::Timestamp) {
    std::lock_guard<std::mutex> lock(recv_mu);
    received.append(buf->RetrieveAllAsString());
  });

  client.Connect();
  CHECK(WaitUntil([&]() { return cli_conn.load() == 1; },
                  std::chrono::milliseconds(2000)));

  // Stop server; client should detect disconnect and arm retry.
  DestroyServerInLoop(srv_loop, std::move(server));
  CHECK(WaitUntil([&]() { return cli_disc.load() == 1; },
                  std::chrono::milliseconds(2000)));

  // Restart server on same port; client should reconnect automatically.
  auto server2 = StartEchoServer(srv_loop, port);
  CHECK(WaitUntil([&]() { return cli_conn.load() == 2; },
                  std::chrono::milliseconds(4000)));

  auto conn = client.Connection();
  CHECK(conn != nullptr);
  if (conn) {
    conn->Send("after-restart");
  }
  CHECK(WaitUntil(
      [&]() {
        std::lock_guard<std::mutex> lock(recv_mu);
        return received == "after-restart";
      },
      std::chrono::milliseconds(2000)));
  conn.reset();

  client.Disconnect();
  CHECK(WaitUntil([&]() { return cli_disc.load() == 2; },
                  std::chrono::milliseconds(2000)));

  DestroyServerInLoop(srv_loop, std::move(server2));
}

void TestConnectorStopRestartAndCancelRetry() {
  const uint16_t port = ReserveUnusedPort();
  te::net::EventLoopThread srv_thread(nullptr, "ConnSrv");
  te::net::EventLoopThread cli_thread(nullptr, "ConnCli");
  te::net::EventLoop* srv_loop = srv_thread.StartLoop();
  te::net::EventLoop* cli_loop = cli_thread.StartLoop();

  std::atomic<int> new_conn_calls{0};
  auto connector = std::make_shared<te::net::Connector>(
      cli_loop, te::net::InetAddress("127.0.0.1", port, false));
  connector->SetNewConnectionCallback([&](int sockfd) {
    new_conn_calls.fetch_add(1, std::memory_order_relaxed);
    te::net::sockets::Close(sockfd);
  });

  connector->Start();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  for (int i = 0; i < 5; ++i) {
    te::net::CountDownLatch done(1);
    cli_loop->RunInLoop([&]() {
      connector->Stop();
      connector->Restart();
      done.CountDown();
    });
    done.Wait();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }

  // Final stop must cancel the pending retry timer.
  connector->Stop();
  auto server = StartEchoServer(srv_loop, port);
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  CHECK(new_conn_calls.load() == 0);

  // Drop connector with no active timer/channel.
  connector.reset();
  DestroyServerInLoop(srv_loop, std::move(server));
}

void TestDestroyConnectorWithPendingRetry() {
  const uint16_t port = ReserveUnusedPort();
  te::net::EventLoopThread cli_thread(nullptr, "DropConnCli");
  te::net::EventLoop* cli_loop = cli_thread.StartLoop();

  std::atomic<int> new_conn_calls{0};
  {
    auto connector = std::make_shared<te::net::Connector>(
        cli_loop, te::net::InetAddress("127.0.0.1", port, false));
    connector->SetNewConnectionCallback([&](int sockfd) {
      new_conn_calls.fetch_add(1, std::memory_order_relaxed);
      te::net::sockets::Close(sockfd);
    });
    connector->Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    // Destroy directly without calling Stop(); ~Connector() must cancel
    // retry_timer_id_.
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  CHECK(new_conn_calls.load() == 0);
}

void TestDestroyClientWhileConnecting() {
  const uint16_t closed_port = ReserveUnusedPort();
  te::net::EventLoopThread srv_thread(nullptr, "DtorSrv");
  te::net::EventLoopThread cli_thread(nullptr, "DtorCli");
  te::net::EventLoop* srv_loop = srv_thread.StartLoop();
  te::net::EventLoop* cli_loop = cli_thread.StartLoop();

  auto server = StartEchoServer(srv_loop, 0);
  const uint16_t open_port = server->LocalAddress().Port();

  for (int i = 0; i < 50; ++i) {
    const uint16_t target_port = (i % 2 == 0) ? closed_port : open_port;
    auto client = std::make_unique<te::net::TcpClient>(
        cli_loop, te::net::InetAddress("127.0.0.1", target_port, false),
        "TransientClient");
    client->EnableRetry();
    client->SetConnectionCallback([](const te::net::TcpConnectionPtr&) {});
    client->Connect();
    client.reset();
  }

  // Drain client loop so queued StopInLoop / ForceClose / ConnectDestroyed
  // complete cleanly before teardown.
  te::net::CountDownLatch drained(1);
  cli_loop->QueueInLoop([&]() { drained.CountDown(); });
  drained.Wait();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  DestroyServerInLoop(srv_loop, std::move(server));
}

void TestDestroyClientWhileConnectedAndWithExternalRef() {
  te::net::EventLoopThread srv_thread(nullptr, "ExtSrv");
  te::net::EventLoopThread cli_thread(nullptr, "ExtCli");
  te::net::EventLoop* srv_loop = srv_thread.StartLoop();
  te::net::EventLoop* cli_loop = cli_thread.StartLoop();

  std::atomic<int> srv_disc{0};
  auto server = StartEchoServer(srv_loop, 0, nullptr, &srv_disc);
  const uint16_t port = server->LocalAddress().Port();

  // Case 1: destroy while connected with no external ref -> force close.
  {
    std::atomic<int> cli_conn{0};
    auto client = std::make_unique<te::net::TcpClient>(
        cli_loop, te::net::InetAddress("127.0.0.1", port, false),
        "ConnectedDtor");
    client->SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
      if (conn->Connected()) {
        cli_conn.fetch_add(1, std::memory_order_relaxed);
      }
    });
    client->Connect();
    CHECK(WaitUntil([&]() { return cli_conn.load() == 1; },
                    std::chrono::milliseconds(2000)));
    client.reset();
    CHECK(WaitUntil([&]() { return srv_disc.load() == 1; },
                    std::chrono::milliseconds(2000)));
  }

  // Case 2: destroy while caller holds external TcpConnectionPtr -> connection
  // stays alive (tests use_count() == 1 C++20 replacement for unique()).
  {
    std::atomic<int> cli_conn{0};
    std::atomic<int> cli_disc{0};
    std::mutex recv_mu;
    std::string received;

    auto client = std::make_unique<te::net::TcpClient>(
        cli_loop, te::net::InetAddress("127.0.0.1", port, false),
        "ExternalRefClient");
    client->SetConnectionCallback([&](const te::net::TcpConnectionPtr& conn) {
      if (conn->Connected()) {
        cli_conn.fetch_add(1, std::memory_order_relaxed);
      } else {
        cli_disc.fetch_add(1, std::memory_order_relaxed);
      }
    });
    client->SetMessageCallback([&](const te::net::TcpConnectionPtr&,
                                   te::net::Buffer* buf, te::net::Timestamp) {
      std::lock_guard<std::mutex> lock(recv_mu);
      received.append(buf->RetrieveAllAsString());
    });
    client->Connect();
    CHECK(WaitUntil([&]() { return cli_conn.load() == 1; },
                    std::chrono::milliseconds(2000)));

    te::net::TcpConnectionPtr ext_conn = client->Connection();
    CHECK(ext_conn != nullptr);
    client.reset();

    if (ext_conn) {
      CHECK(ext_conn->Connected());
      ext_conn->Send("still-alive");
    }
    CHECK(WaitUntil(
        [&]() {
          std::lock_guard<std::mutex> lock(recv_mu);
          return received == "still-alive";
        },
        std::chrono::milliseconds(2000)));
    CHECK(cli_disc.load() == 0);
    CHECK(srv_disc.load() == 1);

    if (ext_conn) {
      ext_conn->Shutdown();
    }
    CHECK(WaitUntil(
        [&]() { return cli_disc.load() == 1 && srv_disc.load() == 2; },
        std::chrono::milliseconds(2000)));
    ext_conn.reset();
  }

  DestroyServerInLoop(srv_loop, std::move(server));
}

}  // namespace

int main() {
  te::net::Logger::SetLogLevel(te::net::Logger::kWarn);

  TestBasicEchoRoundTrip();
  TestAutoReconnectFromClosedPort();
  TestServerRestartAutoReconnect();
  TestConnectorStopRestartAndCancelRetry();
  TestDestroyConnectorWithPendingRetry();
  TestDestroyClientWhileConnecting();
  TestDestroyClientWhileConnectedAndWithExternalRef();

  const int failed = failures.load(std::memory_order_relaxed);
  if (failed != 0) {
    std::cerr << failed << " check(s) failed\n";
    return 1;
  }
  std::cout << "All tcp_client tests passed\n";
  return 0;
}
