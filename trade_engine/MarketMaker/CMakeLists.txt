cmake_minimum_required(VERSION 3.20)

# MarketMaker targets two-sided shortable simulation/derivatives markets
# (or pre-funded spot inventory mode). It consumes gateway::protocol and
# trading_common unidirectionally and never modifies gateway or match engines.
project(
  MarketMaker
  VERSION 0.1.0
  DESCRIPTION "Market-making strategy SDK and Avellaneda-Stoikov engine for TradeEngine"
  LANGUAGES CXX
)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  include(CTest)
endif()

if(NOT TARGET trading_common::trading_common)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../trading_common"
    "${CMAKE_BINARY_DIR}/_deps/trading_common"
  )
endif()

if(NOT TARGET gateway::protocol)
  # gateway/CMakeLists.txt adds its own tests whenever BUILD_TESTING is ON,
  # even when included as a subdirectory. Suppress that here so configuring
  # MarketMaker does not pull in gateway's test targets, and use
  # EXCLUDE_FROM_ALL so unused gateway_order/gateway_market archives are not
  # built by default.
  if(DEFINED BUILD_TESTING)
    set(_mm_had_build_testing TRUE)
    set(_mm_saved_build_testing "${BUILD_TESTING}")
  else()
    set(_mm_had_build_testing FALSE)
  endif()
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../gateway"
    "${CMAKE_BINARY_DIR}/_deps/gateway"
    EXCLUDE_FROM_ALL
  )
  if(_mm_had_build_testing)
    set(BUILD_TESTING "${_mm_saved_build_testing}")
  else()
    unset(BUILD_TESTING)
  endif()
endif()

find_package(Threads REQUIRED)

add_library(
  market_maker
  STATIC
    src/version.cc
    src/local_book_mirror.cc
    src/quote_manager.cc
    src/cancel_throttler.cc
    src/strategy_client.cc
    src/fair_value.cc
    src/as_pricer.cc
    src/toxic_flow_detector.cc
    src/kill_switch.cc
    src/pnl_tracker.cc
    src/multi_symbol_mm.cc
    src/live_gateway_transport.cc
)
add_library(mm::market_maker ALIAS market_maker)

set_target_properties(market_maker PROPERTIES CXX_EXTENSIONS OFF)

target_compile_features(market_maker PUBLIC cxx_std_20)
target_include_directories(
  market_maker
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  market_maker
  PUBLIC
    trading_common::trading_common
    gateway::protocol
  PRIVATE
    Threads::Threads
)
target_compile_options(
  market_maker
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()
