add_executable(
  algo_smoke_test
  smoke_test.cc
)

target_compile_features(algo_smoke_test PRIVATE cxx_std_20)
target_link_libraries(
  algo_smoke_test
  PRIVATE
    algo::engine
    GTest::gtest_main
)
target_compile_options(
  algo_smoke_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(GoogleTest)
gtest_discover_tests(algo_smoke_test)
