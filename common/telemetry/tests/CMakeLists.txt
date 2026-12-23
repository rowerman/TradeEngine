find_package(GTest CONFIG REQUIRED)

add_executable(
  telemetry_unit_tests
  clock_test.cc
  hdr_histogram_test.cc
  latency_tracker_test.cc
  metrics_http_server_test.cc
  metrics_registry_test.cc
  thread_affinity_test.cc
)

target_link_libraries(
  telemetry_unit_tests
  PRIVATE
    telemetry::telemetry
    GTest::gtest_main
)

target_compile_options(
  telemetry_unit_tests
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(GoogleTest)
gtest_discover_tests(telemetry_unit_tests)

add_executable(
  telemetry_performance_tests
  ../src/clock.cc
  ../src/latency_tracker.cc
  ../src/metrics_http_server.cc
  ../src/metrics_registry.cc
  latency_tracker_benchmark_test.cc
  metrics_registry_benchmark_test.cc
)

target_include_directories(
  telemetry_performance_tests
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_link_libraries(
  telemetry_performance_tests
  PRIVATE
    trading_common::trading_common
    Threads::Threads
    GTest::gtest_main
)

if(TELEMETRY_ENABLE_RDTSC)
  target_compile_definitions(
    telemetry_performance_tests
    PRIVATE
      TELEMETRY_ENABLE_RDTSC=1
  )
endif()

# 性能阈值只对优化后的同一份实现生效，避免未指定构建类型时受 -O0 影响。
target_compile_options(
  telemetry_performance_tests
  PRIVATE
    -O3
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(telemetry_performance_tests)

add_executable(
  telemetry_core_cpp17_tests
  core_cpp17_test.cc
)

set_target_properties(
  telemetry_core_cpp17_tests
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

target_link_libraries(
  telemetry_core_cpp17_tests
  PRIVATE
    telemetry::core
)

target_compile_options(
  telemetry_core_cpp17_tests
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(
  NAME telemetry_core_cpp17_tests
  COMMAND telemetry_core_cpp17_tests
)
