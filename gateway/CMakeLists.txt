cmake_minimum_required(VERSION 3.20)

project(
  gateway
  VERSION 0.1.0
  DESCRIPTION "External binary gateways for TradeEngine"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(gateway_protocol INTERFACE)
add_library(gateway::protocol ALIAS gateway_protocol)

target_compile_features(gateway_protocol INTERFACE cxx_std_20)
target_include_directories(
  gateway_protocol
  INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../trading_common/include>
)

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
