// MarketMaker targets two-sided shortable simulation/derivatives markets
// (or pre-funded spot inventory mode).
#pragma once

#include <string_view>

namespace mm {

inline constexpr std::string_view kVersion = "0.1.0";

std::string_view Version() noexcept;

}  // namespace mm
