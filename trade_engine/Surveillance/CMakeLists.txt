cmake_minimum_required(VERSION 3.20)

# Surveillance provides a read-only bypass market surveillance and compliance
# audit engine. It consumes trading_common and common_ds unidirectionally and
# never modifies upstream matching or risk modules.
project(
  Surveillance
  VERSION 0.1.0
  DESCRIPTION "Bypass market surveillance and compliance audit engine for TradeEngine"
  LANGUAGES CXX
)

option(
  SURVEILLANCE_ENABLE_EVENT_BUS
  "Enable optional event_bus adapter support"
  OFF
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
  surveillance_engine
  STATIC
    src/version.cc
    src/config.cc
    src/alert_dispatcher.cc
    src/audit_log.cc
    src/event_log.cc
    src/surveillance_pipeline.cc
    src/event_feed_adapter.cc
    src/window_state.cc
    src/detectors/spoofing_detector.cc
    src/detectors/wash_trade_detector.cc
    src/detectors/layering_detector.cc
    src/detectors/momentum_detector.cc
    src/detectors/cancel_ratio_detector.cc
    src/detectors/auction_detector.cc
)
add_library(surveillance::engine ALIAS surveillance_engine)

set_target_properties(surveillance_engine PROPERTIES CXX_EXTENSIONS OFF)

target_compile_features(surveillance_engine PUBLIC cxx_std_20)
target_include_directories(
  surveillance_engine
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  surveillance_engine
  PUBLIC
    trading_common::trading_common
    common_ds::common_ds
  PRIVATE
    Threads::Threads
)
target_compile_options(
  surveillance_engine
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(SURVEILLANCE_ENABLE_EVENT_BUS)
  if(NOT TARGET event_bus::event_bus)
    if(DEFINED BUILD_TESTING)
      set(SURVEILLANCE_SAVED_BUILD_TESTING "${BUILD_TESTING}")
    endif()
    set(BUILD_TESTING OFF)
    add_subdirectory(
      "${CMAKE_CURRENT_SOURCE_DIR}/../event_bus"
      "${CMAKE_BINARY_DIR}/_deps/event_bus"
    )
    if(DEFINED SURVEILLANCE_SAVED_BUILD_TESTING)
      set(BUILD_TESTING "${SURVEILLANCE_SAVED_BUILD_TESTING}")
      unset(SURVEILLANCE_SAVED_BUILD_TESTING)
    else()
      unset(BUILD_TESTING)
    endif()
  endif()
  target_compile_definitions(surveillance_engine PUBLIC SURVEILLANCE_ENABLE_EVENT_BUS=1)
  target_link_libraries(surveillance_engine PUBLIC event_bus::event_bus)
endif()

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()

add_executable(te_surveillance_scan tools/surveillance_scan_main.cc)
set_target_properties(te_surveillance_scan PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(te_surveillance_scan PRIVATE cxx_std_20)
target_link_libraries(te_surveillance_scan PRIVATE surveillance::engine)
target_compile_options(
  te_surveillance_scan
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)
