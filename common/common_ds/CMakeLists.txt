cmake_minimum_required(VERSION 3.16)

project(
  common_ds
  VERSION 0.1.0
  DESCRIPTION "Reusable lock-free and concurrency data structures for TradeEngine and RaftStorage"
  LANGUAGES CXX
)

find_package(Threads REQUIRED)

add_library(common_ds INTERFACE)
add_library(common_ds::common_ds ALIAS common_ds)

target_compile_features(common_ds INTERFACE cxx_std_17)
target_include_directories(
  common_ds
  INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(common_ds INTERFACE Threads::Threads)

# C++20 通道 concept 与适配器入口（保持与 C++17 核心目标解耦）。
add_library(common_ds_channels INTERFACE)
add_library(common_ds::channels ALIAS common_ds_channels)

target_compile_features(common_ds_channels INTERFACE cxx_std_20)
target_link_libraries(common_ds_channels INTERFACE common_ds::common_ds)

include(CTest)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()
