#ifndef RAFTPROXY_SERVER_AUTH_GUARD_H_
#define RAFTPROXY_SERVER_AUTH_GUARD_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "raftproxy/protocol/resp_value.h"

namespace raftproxy {

// 常量时间字节比较，避免通过提前返回泄露匹配位置。
inline bool ConstantTimeEquals(std::string_view a,
                               std::string_view b) noexcept {
  const std::size_t max_size = a.size() > b.size() ? a.size() : b.size();
  volatile unsigned char diff = (a.size() != b.size()) ? 1 : 0;
  for (std::size_t index = 0; index < max_size; ++index) {
    const unsigned char left =
        index < a.size() ? static_cast<unsigned char>(a[index]) : 0;
    const unsigned char right =
        index < b.size() ? static_cast<unsigned char>(b[index]) : 0;
    diff = static_cast<unsigned char>(diff | (left ^ right));
  }
  return diff == 0;
}

// 单会话鉴权守卫，负责 AUTH 命令与会话认证状态。
class AuthGuard {
 public:
  AuthGuard() = default;

  explicit AuthGuard(std::string required_token)
      : required_token_(std::move(required_token)),
        authenticated_(required_token_.empty()) {}

  // 更新期望口令；空口令表示关闭鉴权并视为已认证。
  void SetRequiredToken(std::string required_token) {
    required_token_ = std::move(required_token);
    authenticated_ = required_token_.empty();
  }

  bool enabled() const noexcept { return !required_token_.empty(); }

  bool is_authenticated() const noexcept {
    return !enabled() || authenticated_;
  }

  // 未认证时仍允许执行的命令。
  static bool IsAllowedUnauthenticated(
      std::string_view upper_command_name) noexcept {
    return upper_command_name == "AUTH" ||
           upper_command_name == "PING";
  }

  static RespValue MakeNoAuthError() {
    return MakeError("NOAUTH Authentication required.");
  }

  // 处理 AUTH 命令：校验参数数量、口令是否启用及常量时间比对。
  RespValue HandleAuthCommand(const RespValue& command) {
    if (command.elements.size() != 2) {
      return MakeError("ERR wrong number of arguments for 'AUTH' command");
    }
    if (!enabled()) {
      return MakeError("ERR Client sent AUTH, but no password is set");
    }
    if (ConstantTimeEquals(command.elements[1].text, required_token_)) {
      authenticated_ = true;
      return MakeSimpleOk();
    }
    // 密码错误时不提升权限，也不清除已有认证状态。
    return MakeError("WRONGPASS invalid password");
  }

  // 鉴权入口：AUTH 在事务中一律拒绝并标记 dirty，其余命令未认证拦截。
  std::optional<RespValue> AuthorizeCommand(
      std::string_view upper_command_name,
      const RespValue& command,
      bool transaction_active,
      bool* mark_dirty) {
    if (upper_command_name == "AUTH") {
      if (transaction_active) {
        if (mark_dirty != nullptr) {
          *mark_dirty = true;
        }
        return MakeError("ERR AUTH is not allowed in MULTI");
      }
      return HandleAuthCommand(command);
    }
    if (!is_authenticated() &&
        !IsAllowedUnauthenticated(upper_command_name)) {
      return MakeNoAuthError();
    }
    return std::nullopt;
  }

 private:
  std::string required_token_;
  bool authenticated_ = true;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_AUTH_GUARD_H_
