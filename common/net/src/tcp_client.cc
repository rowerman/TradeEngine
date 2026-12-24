#include "te/net/tcp_client.h"

#include "te/net/base/logging.h"
#include "te/net/connector.h"
#include "te/net/event_loop.h"
#include "te/net/sockets_ops.h"

namespace te::net {

TcpClient::TcpClient(EventLoop* loop, const InetAddress& server_addr,
                     const std::string& name_arg)
    : loop_(loop),
      connector_(std::make_shared<Connector>(loop, server_addr)),
      name_(name_arg),
      gate_(std::make_shared<LifetimeGate>()) {
  if (loop_ == nullptr) {
    LOG_FATAL << "TcpClient loop is null";
  }
  connector_->SetNewConnectionCallback([this, gate = gate_](int sockfd) {
    std::unique_lock<std::mutex> gate_lock(gate->mutex);
    if (!gate->alive) {
      gate_lock.unlock();
      sockets::Close(sockfd);
      return;
    }
    NewConnection(sockfd, std::move(gate_lock));
  });
  LOG_INFO << "TcpClient::TcpClient[" << name_ << "] - connector "
           << connector_.get();
}

TcpClient::~TcpClient() {
  LOG_INFO << "TcpClient::~TcpClient[" << name_ << "] - connector "
           << connector_.get();
  TcpConnectionPtr conn;
  bool unique = false;
  {
    std::lock_guard<std::mutex> gate_lock(gate_->mutex);
    gate_->alive = false;
    std::lock_guard<std::mutex> lock(mutex_);
    // C++20 compatible replacement for std::shared_ptr::unique().
    unique = (connection_.use_count() == 1);
    if (unique) {
      conn = std::move(connection_);
    } else {
      connection_.reset();
    }
  }
  connector_->Stop();
  if (conn) {
    conn->ForceClose();
  }
}

void TcpClient::Connect() {
  LOG_INFO << "TcpClient::Connect[" << name_ << "] - connecting to "
           << connector_->ServerAddress().ToIpPort();
  connect_.store(true, std::memory_order_release);
  connector_->Start();
}

void TcpClient::Disconnect() {
  connect_.store(false, std::memory_order_release);
  TcpConnectionPtr conn;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    conn = connection_;
  }
  if (conn) {
    conn->Shutdown();
  }
}

void TcpClient::Stop() {
  connect_.store(false, std::memory_order_release);
  connector_->Stop();
}

TcpConnectionPtr TcpClient::Connection() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return connection_;
}

void TcpClient::NewConnection(int sockfd,
                              std::unique_lock<std::mutex> gate_lock) {
  loop_->AssertInLoopThread();
  auto gate = gate_;
  const InetAddress peer_addr(sockets::GetPeerAddr(sockfd));
  const std::string conn_name =
      name_ + ":" + peer_addr.ToIpPort() + "#" + std::to_string(next_conn_id_++);
  const InetAddress local_addr(sockets::GetLocalAddr(sockfd));

  ConnectionCallback conn_cb;
  MessageCallback msg_cb;
  WriteCompleteCallback write_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    conn_cb = connection_callback_;
    msg_cb = message_callback_;
    write_cb = write_complete_callback_;
  }

  TcpConnectionPtr conn = std::make_shared<TcpConnection>(
      loop_, conn_name, sockfd, local_addr, peer_addr);
  conn->SetConnectionCallback(std::move(conn_cb));
  conn->SetMessageCallback(std::move(msg_cb));
  conn->SetWriteCompleteCallback(std::move(write_cb));
  conn->SetCloseCallback([this, gate](const TcpConnectionPtr& c) {
    std::unique_lock<std::mutex> lock(gate->mutex);
    if (!gate->alive) {
      lock.unlock();
      c->GetLoop()->QueueInLoop([c]() { c->ConnectDestroyed(); });
      return;
    }
    RemoveConnection(c, std::move(lock));
  });

  {
    std::lock_guard<std::mutex> lock(mutex_);
    connection_ = conn;
  }

  // Unlock before calling user callbacks (ConnectEstablished). Do not touch
  // `this` after unlocking `gate_lock`.
  gate_lock.unlock();

  {
    std::lock_guard<std::mutex> check_lock(gate->mutex);
    if (!gate->alive) {
      conn->ConnectDestroyed();
      return;
    }
  }

  conn->ConnectEstablished();

  bool should_force_close = false;
  {
    std::lock_guard<std::mutex> check_lock(gate->mutex);
    if (!gate->alive && conn.use_count() == 1) {
      should_force_close = true;
    }
  }
  if (should_force_close) {
    conn->ForceClose();
  }
}

void TcpClient::RemoveConnection(const TcpConnectionPtr& conn,
                                 std::unique_lock<std::mutex> gate_lock) {
  loop_->AssertInLoopThread();
  EventLoop* loop = loop_;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (connection_ == conn) {
      connection_.reset();
    }
  }
  if (retry_.load(std::memory_order_acquire) &&
      connect_.load(std::memory_order_acquire)) {
    LOG_INFO << "TcpClient::RemoveConnection[" << name_
             << "] - Reconnecting to "
             << connector_->ServerAddress().ToIpPort();
    connector_->Restart();
  }
  gate_lock.unlock();
  loop->QueueInLoop([conn]() { conn->ConnectDestroyed(); });
}

}  // namespace te::net
