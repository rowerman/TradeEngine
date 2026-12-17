find_package(GTest CONFIG REQUIRED)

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
