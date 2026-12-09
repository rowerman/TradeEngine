add_executable(
  smoke_test
  smoke_test.cc
)

target_link_libraries(
  smoke_test
  PRIVATE
    omsledger::omsledger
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
