#pragma once

#include <concepts>

namespace trading {

// 从输入通道读取下一条指令。
template <typename Channel, typename T>
concept OrderInputChannel = requires(Channel& channel, T& value) {
  { channel.TryPop(value) } -> std::convertible_to<bool>;
};

// 向输出通道写入下一条事件。
template <typename Channel, typename T>
concept EventOutputChannel = requires(Channel& channel, const T& value) {
  { channel.TryPush(value) } -> std::convertible_to<bool>;
};

}  // namespace trading
