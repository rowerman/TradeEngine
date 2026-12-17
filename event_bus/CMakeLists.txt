cmake_minimum_required(VERSION 3.20)

project(
  event_bus
  VERSION 0.1.0
  DESCRIPTION "Shared-memory sequenced event bus for TradeEngine"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CTest)
find_package(Threads REQUIRED)

add_library(
  event_bus
  STATIC
    src/shm_journal.cc
)
add_library(event_bus::event_bus ALIAS event_bus)

target_compile_features(event_bus PUBLIC cxx_std_20)
target_include_directories(
  event_bus
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  event_bus
  PUBLIC
    Threads::Threads
)
target_compile_options(
  event_bus
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(CMAKE_CXX_FLAGS MATCHES "(^| )-fsanitize=thread")
  # GCC 不支持在 TSan 下检查显式 fence，但原子插桩与运行时检查仍需保留。
  target_compile_options(event_bus PRIVATE -Wno-tsan)
  target_compile_options(event_bus INTERFACE -Wno-tsan)
endif()

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
