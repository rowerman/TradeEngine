#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "gateway/order/session_fsm.h"
#include "trading_common/events.h"

namespace gateway::order {

// 指令提交回调；生产环境绑定 ShmPublisher<OrderCommand>::TryPush。
using OrderCommandSubmitter =
    std::function<bool(const trading::OrderCommand&)>;

struct OrderEntryGatewayConfig {
  std::string bind_address{"127.0.0.1"};
  std::uint16_t port{0};
  std::size_t max_connections{1024};
  std::size_t max_sessions{4096};
  std::size_t max_input_buffer_bytes{64 * 1024};
  std::size_t max_output_buffer_bytes{1024 * 1024};
  std::size_t max_pending_reports{4096};
  SessionConfig session;
};

// 单线程 epoll 报盘网关；逻辑会话和回报缓存跨 TCP 断线保留。
class OrderEntryGateway final {
 public:
  OrderEntryGateway(OrderEntryGatewayConfig config,
                    SessionAuthenticator authenticator,
                    OrderCommandSubmitter submitter);
  ~OrderEntryGateway();

  OrderEntryGateway(const OrderEntryGateway&) = delete;
  OrderEntryGateway& operator=(const OrderEntryGateway&) = delete;
  OrderEntryGateway(OrderEntryGateway&&) = delete;
  OrderEntryGateway& operator=(OrderEntryGateway&&) = delete;

  // 创建监听套接字和 epoll 实例；成功后由 Run() 驱动事件循环。
  [[nodiscard]] bool Start(std::string* error = nullptr);

  // 唤醒并结束 Run()；可在任意线程调用。
  void Stop() noexcept;

  // 在当前线程阻塞运行事件循环，直到 Stop() 或致命系统错误。
  void Run() noexcept;

  // 排队一笔核心回报；无效类型或队列满时返回 false。
  [[nodiscard]] bool PublishReport(SessionId session_id,
                                   wire::OrderMessage message);

  [[nodiscard]] std::uint16_t local_port() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gateway::order
