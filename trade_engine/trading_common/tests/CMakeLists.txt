add_executable(
  trading_common_unit_tests
  channel_concepts_test.cc
  daily_bar_source_test.cc
  events_test.cc
  fixed_point_test.cc
  layout_test.cc
  spin_wait_test.cc
  types_test.cc
)

target_link_libraries(
  trading_common_unit_tests
  PRIVATE
    trading_common::trading_common
    GTest::gtest_main
)

target_compile_options(
  trading_common_unit_tests
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(GoogleTest)
gtest_discover_tests(trading_common_unit_tests)
