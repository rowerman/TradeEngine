#pragma once

#include <string_view>

namespace feedhub {

// 工程名称，供日志、诊断和外部集成识别当前模块。
inline constexpr std::string_view kProjectName = "FeedHub";
// 工程版本，与 CMake 项目的版本保持一致。
inline constexpr std::string_view kProjectVersion = "0.1.0";

}  // namespace feedhub

