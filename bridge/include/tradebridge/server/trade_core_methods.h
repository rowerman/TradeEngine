#ifndef TRADEBRIDGE_SERVER_TRADE_CORE_METHODS_H_
#define TRADEBRIDGE_SERVER_TRADE_CORE_METHODS_H_

#include <cstdint>

namespace tradebridge {

inline constexpr std::uint32_t kTradeCoreSubmitOrderRpcMethod = 401;
inline constexpr std::uint32_t kTradeCoreStatusRpcMethod = 402;

}  // namespace tradebridge

#endif  // TRADEBRIDGE_SERVER_TRADE_CORE_METHODS_H_
