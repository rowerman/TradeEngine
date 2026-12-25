#include "te/net/tcp_server.h"

#include "te/net/acceptor.h"
#include "te/net/base/countdown_latch.h"
#include "te/net/base/logging.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread_pool.h"
#include "te/net/sockets_ops.h"

#include <cerrno>
#include <utility>
#include <vector>

namespace te::net {

namespace {

struct BarrierGuard {
  std::shared_ptr<CountDownLatch> latch;

  explicit BarrierGuard(std::shared_ptr<CountDownLatch> l)
      : latch(std::move(l)) {}
  ~BarrierGuard() {
    if (latch) {
      latch->CountDown();
    }
  }
};

}  // namespace

TcpServer::TcpServer(EventLoop* loop, const InetAddress& listen_addr,
                     const std::string& name_arg, Option option)
    : loop_(loop),
      ip_port_(listen_addr.ToIpPort()),
      name_(name_arg),
      acceptor_(std::make_unique<Acceptor>(loop, listen_addr,
                                           option == kReusePort)),
      thread_pool_(std::make_shared<EventLoopThreadPool>(loop, name_)),
      alive_(std::make_shared<std::atomic<bool>>(true)) {
  if (loop_ == nullptr) {
    LOG_FATAL << "TcpServer loop is null";
  }
  acceptor_->SetNewConnectionCallback(
      [this](int sockfd, const InetAddress& peer_addr) {
        NewConnection(sockfd, peer_addr);
      });
}

TcpServer::~TcpServer() {
  loop_->AssertInLoopThread();
  alive_->store(false, std::memory_order_release);
  LOG_TRACE << "TcpServer::~TcpServer [" << name_ << "] destructing";

  // Stop accepting new connections before tearing down active ones.
  acceptor_.reset();

  std::vector<TcpConnectionPtr> sub_loop_conns;
  for (auto& item : connections_) {
    TcpConnectionPtr conn(std::move(item.second));
    item.second.reset();
    EventLoop* io_loop = conn->GetLoop();
    if (io_loop == loop_) {
      conn->ConnectDestroyed();
    } else {
      sub_loop_conns.push_back(std::move(conn));
    }
  }
  connections_.clear();

  // Wait for ConnectDestroyed() to finish on every sub-loop before
  // thread_pool_ stops and joins worker threads (EventLoop::Loop() does not
  // drain pending functors after quit_ is set).
  if (!sub_loop_conns.empty()) {
    auto latch =
        std::make_shared<CountDownLatch>(static_cast<int>(sub_loop_conns.size()));
    for (auto& conn : sub_loop_conns) {
      EventLoop* io_loop = conn->GetLoop();
      auto guard = std::make_shared<BarrierGuard>(latch);
      thread_pool_->QueueOnWorkerIfRunning(
          io_loop, [conn, guard]() { conn->ConnectDestroyed(); });
    }
    latch->Wait();
  }

  // FIFO barrier on every still-running worker loop so any in-flight
  // RemoveConnectionInLoop() -> ConnectDestroyed() finishes before
  // thread_pool_ stops and joins worker threads.
  thread_pool_->DrainWorkers();
  thread_pool_.reset();
}

InetAddress TcpServer::LocalAddress() const noexcept {
  return acceptor_->LocalAddress();
}

void TcpServer::SetThreadNum(int num_threads) {
  if (started_.load(std::memory_order_acquire) != 0) {
    LOG_WARN << "TcpServer::SetThreadNum[" << name_
             << "] ignored after Start()";
    return;
  }
  thread_pool_->SetThreadNum(num_threads);
}

bool TcpServer::Start(int* saved_errno) {
  if (started_.load(std::memory_order_acquire) != 0) {
    if (saved_errno != nullptr) {
      *saved_errno = 0;
    }
    return true;
  }

  if (!loop_->IsInLoopThread()) {
    bool ok = false;
    int err = 0;
    auto latch = std::make_shared<CountDownLatch>(1);
    loop_->RunInLoop([this, &ok, &err, latch]() {
      ok = Start(&err);
      latch->CountDown();
    });
    latch->Wait();
    if (saved_errno != nullptr) {
      *saved_errno = err;
    }
    if (!ok) {
      errno = err;
    }
    return ok;
  }

  if (started_.load(std::memory_order_acquire) != 0) {
    if (saved_errno != nullptr) {
      *saved_errno = 0;
    }
    return true;
  }

  int err = 0;
  if (!acceptor_->Listen(&err)) {
    if (saved_errno != nullptr) {
      *saved_errno = err;
    }
    errno = err;
    return false;
  }

  thread_pool_->Start(thread_init_callback_);
  started_.store(1, std::memory_order_release);
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return true;
}

void TcpServer::NewConnection(int sockfd, const InetAddress& peer_addr) {
  loop_->AssertInLoopThread();
  EventLoop* io_loop = thread_pool_->GetNextLoop();
  const std::string conn_name =
      name_ + "-" + ip_port_ + "#" + std::to_string(next_conn_id_++);

  LOG_INFO << "TcpServer::NewConnection [" << name_ << "] - new connection ["
           << conn_name << "] from " << peer_addr.ToIpPort();

  const InetAddress local_addr(sockets::GetLocalAddr(sockfd));
  TcpConnectionPtr conn = std::make_shared<TcpConnection>(
      io_loop, conn_name, sockfd, local_addr, peer_addr);
  connections_[conn_name] = conn;
  conn->SetConnectionCallback(connection_callback_);
  conn->SetMessageCallback(message_callback_);
  conn->SetWriteCompleteCallback(write_complete_callback_);
  conn->SetCloseCallback(
      [this, alive = alive_, loop = loop_](const TcpConnectionPtr& c) {
        if (!alive->load(std::memory_order_acquire)) {
          return;
        }
        loop->RunInLoop([this, alive, c]() {
          if (alive->load(std::memory_order_acquire)) {
            RemoveConnectionInLoop(c);
          }
        });
      });

  io_loop->RunInLoop([conn]() { conn->ConnectEstablished(); });
}

void TcpServer::RemoveConnectionInLoop(const TcpConnectionPtr& conn) {
  loop_->AssertInLoopThread();
  LOG_INFO << "TcpServer::RemoveConnectionInLoop [" << name_
           << "] - connection " << conn->Name();
  const size_t n = connections_.erase(conn->Name());
  if (n != 1) {
    LOG_WARN << "TcpServer::RemoveConnectionInLoop [" << name_
             << "] - connection " << conn->Name() << " not found";
  }
  EventLoop* io_loop = conn->GetLoop();
  io_loop->QueueInLoop([conn]() { conn->ConnectDestroyed(); });
}

}  // namespace te::net
