add_executable(
  smoke_test
  trading_common_smoke_test.cc
)

target_link_libraries(
  smoke_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  smoke_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(GoogleTest)
gtest_discover_tests(smoke_test)

add_executable(
  spsc_queue_test
  common/spsc_queue_test.cc
)

target_link_libraries(
  spsc_queue_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  spsc_queue_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(spsc_queue_test)
