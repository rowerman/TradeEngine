find_package(GTest CONFIG REQUIRED)

add_executable(
  event_bus_unit_tests
  shm_journal_test.cc
  shm_channel_test.cc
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

target_include_directories(
  event_bus_unit_tests
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../trading_common/include
)

include(GoogleTest)
gtest_discover_tests(event_bus_unit_tests)

add_executable(
  event_bus_ipc_test
  shm_ipc_test.cc
)

target_link_libraries(
  event_bus_ipc_test
  PRIVATE
    event_bus::event_bus
    GTest::gtest_main
)

target_include_directories(
  event_bus_ipc_test
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../FeedHub/include
)

target_compile_options(
  event_bus_ipc_test
  PRIVATE
    -O3
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(event_bus_ipc_test)

add_executable(
  event_bus_deterministic_replay_test
  deterministic_replay_test.cc
)

target_link_libraries(
  event_bus_deterministic_replay_test
  PRIVATE
    event_bus::event_bus
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  event_bus_deterministic_replay_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(event_bus_deterministic_replay_test)
