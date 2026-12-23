cmake_minimum_required(VERSION 3.20)

project(
  trading_common
  VERSION 0.1.0
  DESCRIPTION "Shared trading contracts for TradeEngine modules"
  LANGUAGES CXX
)

if(NOT TARGET common_ds::channels)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../common/common_ds"
    "${CMAKE_BINARY_DIR}/_deps/common_ds"
  )
endif()

add_library(trading_common INTERFACE)
add_library(trading_common::trading_common ALIAS trading_common)

target_compile_features(trading_common INTERFACE cxx_std_20)
target_include_directories(
  trading_common
  INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  trading_common
  INTERFACE
    common_ds::channels
)

include(CTest)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()
