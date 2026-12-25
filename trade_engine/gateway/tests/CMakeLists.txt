find_package(GTest CONFIG REQUIRED)

if(NOT TARGET event_bus::event_bus)
  set(GATEWAY_SAVED_BUILD_TESTING "${BUILD_TESTING}")
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../event_bus"
    "${CMAKE_BINARY_DIR}/_deps/event_bus"
  )
  set(BUILD_TESTING "${GATEWAY_SAVED_BUILD_TESTING}")
endif()

add_executable(
  gateway_wire_codec_test
  wire_codec_test.cc
)

target_link_libraries(
  gateway_wire_codec_test
  PRIVATE
    gateway::protocol
    GTest::gtest_main
)

target_compile_options(
  gateway_wire_codec_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(GoogleTest)
gtest_discover_tests(gateway_wire_codec_test)

add_executable(
  gateway_order_entry_test
  order_gateway_test.cc
)

target_link_libraries(
  gateway_order_entry_test
  PRIVATE
    gateway::order
    event_bus::event_bus
    GTest::gtest_main
)

target_compile_options(
  gateway_order_entry_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(gateway_order_entry_test)

add_executable(
  gateway_rate_limiter_test
  rate_limiter_test.cc
)

target_link_libraries(
  gateway_rate_limiter_test
  PRIVATE
    gateway::order
    GTest::gtest_main
)

target_compile_options(
  gateway_rate_limiter_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(gateway_rate_limiter_test)

add_executable(
  gateway_drop_copy_test
  drop_copy_tap_test.cc
)

target_link_libraries(
  gateway_drop_copy_test
  PRIVATE
    gateway::order
    event_bus::event_bus
    GTest::gtest_main
)

target_include_directories(
  gateway_drop_copy_test
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../OmsLedger/include"
)

target_compile_options(
  gateway_drop_copy_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(gateway_drop_copy_test)

add_executable(
  gateway_market_data_test
  md_gateway_test.cc
)

target_link_libraries(
  gateway_market_data_test
  PRIVATE
    gateway::market
    GTest::gtest_main
)

target_include_directories(
  gateway_market_data_test
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../FeedHub/include"
)

target_compile_options(
  gateway_market_data_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(gateway_market_data_test)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_test(
  NAME GatewayExternalClientSelfTest
  COMMAND
    "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/mock_client.py"
    --self-test
)
set_tests_properties(
  GatewayExternalClientSelfTest
  PROPERTIES TIMEOUT 10
)

add_executable(
  gateway_e2e_test
  e2e_gateway_test.cc
)

target_link_libraries(
  gateway_e2e_test
  PRIVATE
    gateway::order
    gateway::market
    event_bus::event_bus
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_definitions(
  gateway_e2e_test
  PRIVATE
    GATEWAY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/.."
    GATEWAY_TEST_PYTHON="${Python3_EXECUTABLE}"
)

target_compile_options(
  gateway_e2e_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(
  gateway_e2e_test
  DISCOVERY_TIMEOUT 20
  PROPERTIES TIMEOUT 30
)

# Standalone comparison benchmark (intentionally excluded from ctest).
add_executable(
  gateway_bench
  gateway_bench.cc
)

target_link_libraries(
  gateway_bench
  PRIVATE
    gateway::order
    gateway::market
)

if(GATEWAY_USE_TE_NET)
  target_compile_definitions(gateway_bench PRIVATE GATEWAY_USE_TE_NET=1)
endif()

target_compile_options(
  gateway_bench
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)
