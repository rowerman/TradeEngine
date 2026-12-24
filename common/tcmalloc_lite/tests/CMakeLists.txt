add_executable(te_tcmalloc_lite_smoke_test smoke_test.cc)
set_target_properties(te_tcmalloc_lite_smoke_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_tcmalloc_lite_smoke_test PRIVATE te::tcmalloc_lite)
target_compile_options(
    te_tcmalloc_lite_smoke_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_smoke_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_tcmalloc_lite_smoke_test>
    )
else()
    add_test(NAME te_tcmalloc_lite_smoke_test COMMAND te_tcmalloc_lite_smoke_test)
endif()

add_executable(te_tcmalloc_lite_system_alloc_test unit/system_alloc_test.cc)
set_target_properties(
    te_tcmalloc_lite_system_alloc_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_system_alloc_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_system_alloc_test
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
)
target_compile_options(
    te_tcmalloc_lite_system_alloc_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_system_alloc_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_system_alloc_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_system_alloc_test
        COMMAND te_tcmalloc_lite_system_alloc_test
    )
endif()

add_executable(
    te_tcmalloc_lite_object_pool_test
    unit/object_pool_test.cc
)
set_target_properties(
    te_tcmalloc_lite_object_pool_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_object_pool_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_object_pool_test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_compile_options(
    te_tcmalloc_lite_object_pool_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_object_pool_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_object_pool_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_object_pool_test
        COMMAND te_tcmalloc_lite_object_pool_test
    )
endif()

add_executable(
    te_tcmalloc_lite_size_class_test
    unit/size_class_test.cc
)
set_target_properties(
    te_tcmalloc_lite_size_class_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_size_class_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_size_class_test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_compile_options(
    te_tcmalloc_lite_size_class_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_size_class_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_size_class_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_size_class_test
        COMMAND te_tcmalloc_lite_size_class_test
    )
endif()

add_executable(
    te_tcmalloc_lite_free_list_test
    unit/free_list_test.cc
)
set_target_properties(
    te_tcmalloc_lite_free_list_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_free_list_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_free_list_test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_compile_options(
    te_tcmalloc_lite_free_list_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_free_list_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_free_list_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_free_list_test
        COMMAND te_tcmalloc_lite_free_list_test
    )
endif()

add_executable(
    te_tcmalloc_lite_span_list_test
    unit/span_list_test.cc
)
set_target_properties(
    te_tcmalloc_lite_span_list_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_span_list_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_span_list_test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_compile_options(
    te_tcmalloc_lite_span_list_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_span_list_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_span_list_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_span_list_test
        COMMAND te_tcmalloc_lite_span_list_test
    )
endif()

add_executable(
    te_tcmalloc_lite_page_map_test
    unit/page_map_test.cc
)
set_target_properties(
    te_tcmalloc_lite_page_map_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_page_map_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_page_map_test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_compile_options(
    te_tcmalloc_lite_page_map_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_page_map_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_page_map_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_page_map_test
        COMMAND te_tcmalloc_lite_page_map_test
    )
endif()

add_executable(
    te_tcmalloc_lite_page_cache_test
    unit/page_cache_test.cc
)
set_target_properties(
    te_tcmalloc_lite_page_cache_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_page_cache_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_page_cache_test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_compile_options(
    te_tcmalloc_lite_page_cache_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_page_cache_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_page_cache_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_page_cache_test
        COMMAND te_tcmalloc_lite_page_cache_test
    )
endif()

add_executable(
    te_tcmalloc_lite_central_cache_test
    unit/central_cache_test.cc
)
set_target_properties(
    te_tcmalloc_lite_central_cache_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_central_cache_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_central_cache_test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_compile_options(
    te_tcmalloc_lite_central_cache_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_central_cache_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_central_cache_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_central_cache_test
        COMMAND te_tcmalloc_lite_central_cache_test
    )
endif()

add_executable(
    te_tcmalloc_lite_thread_cache_test
    unit/thread_cache_test.cc
)
set_target_properties(
    te_tcmalloc_lite_thread_cache_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_thread_cache_test
    PRIVATE
        te::tcmalloc_lite
)
target_include_directories(
    te_tcmalloc_lite_thread_cache_test
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_compile_options(
    te_tcmalloc_lite_thread_cache_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_thread_cache_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_thread_cache_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_thread_cache_test
        COMMAND te_tcmalloc_lite_thread_cache_test
    )
endif()

add_executable(
    te_tcmalloc_lite_api_test
    unit/tcmalloc_lite_api_test.cc
)
set_target_properties(
    te_tcmalloc_lite_api_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_api_test
    PRIVATE
        te::tcmalloc_lite
)
target_compile_options(
    te_tcmalloc_lite_api_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_api_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_api_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_api_test
        COMMAND te_tcmalloc_lite_api_test
    )
endif()

add_executable(
    te_tcmalloc_lite_adapters_test
    unit/adapters_test.cc
)
set_target_properties(
    te_tcmalloc_lite_adapters_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_adapters_test
    PRIVATE
        te::tcmalloc_lite
)
target_compile_options(
    te_tcmalloc_lite_adapters_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    add_test(
        NAME te_tcmalloc_lite_adapters_test
        COMMAND setarch x86_64 -R
                $<TARGET_FILE:te_tcmalloc_lite_adapters_test>
    )
else()
    add_test(
        NAME te_tcmalloc_lite_adapters_test
        COMMAND te_tcmalloc_lite_adapters_test
    )
endif()

# Standalone benchmark executable (not registered with ctest).
add_executable(
    te_tcmalloc_lite_bench
    bench/tcmalloc_lite_bench.cc
)
set_target_properties(
    te_tcmalloc_lite_bench
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_tcmalloc_lite_bench
    PRIVATE
        te::tcmalloc_lite
)
target_compile_options(
    te_tcmalloc_lite_bench
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)
