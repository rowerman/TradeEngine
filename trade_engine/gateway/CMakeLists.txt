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

if(NOT TARGET common_ds::common_ds)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../common/common_ds"
    "${CMAKE_BINARY_DIR}/_deps/common_ds"
  )
endif()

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
target_link_libraries(gateway_protocol INTERFACE common_ds::common_ds)

option(GATEWAY_USE_TE_NET "Use te::net Reactor library for gateway I/O" OFF)

if(GATEWAY_USE_TE_NET)
  if(NOT TARGET te::net)
    add_subdirectory(
      "${CMAKE_CURRENT_SOURCE_DIR}/../../common/net"
      "${CMAKE_BINARY_DIR}/_deps/te_net"
    )
  endif()
  set(GATEWAY_ORDER_IMPL_SRC src/order/order_gateway_te_net.cc)
  set(GATEWAY_MARKET_IMPL_SRC src/market/md_gateway_te_net.cc)
else()
  set(GATEWAY_ORDER_IMPL_SRC src/order/order_gateway.cc)
  set(GATEWAY_MARKET_IMPL_SRC src/market/md_gateway.cc)
endif()

add_library(
  gateway_order
  STATIC
    src/order/drop_copy_tap.cc
    ${GATEWAY_ORDER_IMPL_SRC}
    src/order/session_fsm.cc
)
add_library(gateway::order ALIAS gateway_order)

target_compile_features(gateway_order PUBLIC cxx_std_20)
target_include_directories(
  gateway_order
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../trading_common/include>
)
target_link_libraries(gateway_order PUBLIC gateway::protocol)
if(GATEWAY_USE_TE_NET)
  target_link_libraries(gateway_order PRIVATE te::net)
  target_compile_definitions(gateway_order PRIVATE GATEWAY_USE_TE_NET=1)
endif()
target_compile_options(
  gateway_order
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_library(
  gateway_market
  STATIC
    ${GATEWAY_MARKET_IMPL_SRC}
)
add_library(gateway::market ALIAS gateway_market)

target_compile_features(gateway_market PUBLIC cxx_std_20)
target_include_directories(
  gateway_market
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../trading_common/include>
)
target_link_libraries(gateway_market PUBLIC gateway::protocol)
if(GATEWAY_USE_TE_NET)
  target_link_libraries(gateway_market PRIVATE te::net)
  target_compile_definitions(gateway_market PRIVATE GATEWAY_USE_TE_NET=1)
endif()
target_compile_options(
  gateway_market
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
