include(GoogleTest)

add_executable(common_ds_cpp17_test common_ds_cpp17_test.cc)
target_compile_features(common_ds_cpp17_test PRIVATE cxx_std_17)
set_target_properties(
  common_ds_cpp17_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(
  common_ds_cpp17_test
  PRIVATE
    common_ds::common_ds
    GTest::gtest_main
)
target_compile_options(
  common_ds_cpp17_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)
gtest_discover_tests(common_ds_cpp17_test)

add_executable(common_ds_cpp20_test common_ds_cpp20_test.cc)
target_compile_features(common_ds_cpp20_test PRIVATE cxx_std_20)
set_target_properties(
  common_ds_cpp20_test
  PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(
  common_ds_cpp20_test
  PRIVATE
    common_ds::channels
    GTest::gtest_main
)
target_compile_options(
  common_ds_cpp20_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)
gtest_discover_tests(common_ds_cpp20_test)
