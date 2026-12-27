cmake_minimum_required(VERSION 3.20)

# MarginClearing provides a margin, mark-to-market, liquidation and ADL
# engine for linear derivatives and multi-asset clearing. It consumes
# trading_common and common_ds unidirectionally and never modifies PretradeRisk
# or OmsLedger.
project(
  MarginClearing
  VERSION 0.1.0
  DESCRIPTION "Margin, real-time risk and multi-asset clearing engine for TradeEngine"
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

if(NOT TARGET common_ds::common_ds)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../common/common_ds"
    "${CMAKE_BINARY_DIR}/_deps/common_ds"
  )
endif()

find_package(Threads REQUIRED)

add_library(
  margin_clearing
  STATIC
    src/version.cc
    src/cash_ledger.cc
    src/position_ledger.cc
    src/mark_price_engine.cc
    src/risk_tier.cc
    src/margin_calculator.cc
    src/funding_settler.cc
    src/liquidation_engine.cc
    src/insurance_adl.cc
    src/clearing_auditor.cc
    src/settlement_cycle.cc
    src/snapshot.cc
)
add_library(margin::clearing ALIAS margin_clearing)

set_target_properties(margin_clearing PROPERTIES CXX_EXTENSIONS OFF)

target_compile_features(margin_clearing PUBLIC cxx_std_20)
target_include_directories(
  margin_clearing
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  margin_clearing
  PUBLIC
    trading_common::trading_common
    common_ds::common_ds
  PRIVATE
    Threads::Threads
)
target_compile_options(
  margin_clearing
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
