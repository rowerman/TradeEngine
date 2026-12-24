#pragma once

namespace te::coro {

inline constexpr int kVersionMajor = 0;
inline constexpr int kVersionMinor = 1;
inline constexpr int kVersionPatch = 0;
inline constexpr const char* kVersionString = "0.1.0";

const char* Version() noexcept;

}  // namespace te::coro
