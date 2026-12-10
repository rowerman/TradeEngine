add_executable(
  trading_runtime_test
  runtime/trading_runtime_test.cc
)

target_link_libraries(
  trading_runtime_test
  PRIVATE
    tradebridge::runtime
    GTest::gtest_main
)

target_compile_options(
  trading_runtime_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(NAME trading_runtime_test COMMAND trading_runtime_test)
set_tests_properties(
  trading_runtime_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261210-1.json"
    TIMEOUT 120
)

add_executable(
  feed_bridge_test
  runtime/feed_bridge_test.cc
)

target_link_libraries(
  feed_bridge_test
  PRIVATE
    tradebridge::runtime
    GTest::gtest_main
)

target_compile_options(
  feed_bridge_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(NAME feed_bridge_test COMMAND feed_bridge_test)
set_tests_properties(
  feed_bridge_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_F1_2_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261210-2.json;TRADEBRIDGE_RESULT_SUFFIX=normal"
    TIMEOUT 180
)
