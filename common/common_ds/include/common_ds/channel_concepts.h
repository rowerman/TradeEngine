#pragma once

#include <concepts>

namespace common_ds {

// 从输入通道读取下一条元素（C++20）。
template <typename Channel, typename T>
concept InputChannel = requires(Channel& channel, T& value) {
  { channel.TryPop(value) } -> std::convertible_to<bool>;
};

// 向输出通道写入下一条元素（C++20）。
template <typename Channel, typename T>
concept OutputChannel = requires(Channel& channel, const T& value) {
  { channel.TryPush(value) } -> std::convertible_to<bool>;
};

}  // namespace common_ds
