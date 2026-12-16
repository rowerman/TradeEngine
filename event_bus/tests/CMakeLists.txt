find_package(GTest CONFIG REQUIRED)

add_executable(
  event_bus_unit_tests
  shm_journal_test.cc
)

target_link_libraries(
  event_bus_unit_tests
  PRIVATE
    event_bus::event_bus
    GTest::gtest_main
)

target_compile_options(
  event_bus_unit_tests
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(GoogleTest)
gtest_discover_tests(event_bus_unit_tests)
