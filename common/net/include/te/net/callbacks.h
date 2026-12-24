#pragma once

#include "te/net/base/timestamp.h"

#include <cstddef>
#include <functional>
#include <memory>

namespace te::net {

class Buffer;
class EventLoop;
class TcpConnection;

using TcpConnectionPtr = std::shared_ptr<TcpConnection>;
using TimerCallback = std::function<void()>;
using ConnectionCallback = std::function<void(const TcpConnectionPtr&)>;
using CloseCallback = std::function<void(const TcpConnectionPtr&)>;
using WriteCompleteCallback = std::function<void(const TcpConnectionPtr&)>;
using HighWaterMarkCallback =
    std::function<void(const TcpConnectionPtr&, size_t)>;
using MessageCallback =
    std::function<void(const TcpConnectionPtr&, Buffer*, Timestamp)>;
using ThreadInitCallback = std::function<void(EventLoop*)>;
using EventCallback = std::function<void()>;
using ReadEventCallback = std::function<void(Timestamp)>;

}  // namespace te::net
