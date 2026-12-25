add_executable(te_io_uring_smoke_test smoke_test.cc)
set_target_properties(te_io_uring_smoke_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_smoke_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_smoke_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_smoke_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_smoke_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_smoke_test>
    )
else()
    add_test(NAME te_io_uring_smoke_test COMMAND te_io_uring_smoke_test)
endif()

add_executable(te_io_uring_ring_memory_test ring_memory_test.cc)
set_target_properties(te_io_uring_ring_memory_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_ring_memory_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_ring_memory_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_ring_memory_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_ring_memory_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_ring_memory_test>
    )
else()
    add_test(NAME te_io_uring_ring_memory_test COMMAND te_io_uring_ring_memory_test)
endif()

add_executable(te_io_uring_sqe_test sqe_test.cc)
set_target_properties(te_io_uring_sqe_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_sqe_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_sqe_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_sqe_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_sqe_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_sqe_test>
    )
else()
    add_test(NAME te_io_uring_sqe_test COMMAND te_io_uring_sqe_test)
endif()

add_executable(te_io_uring_cqe_test cqe_test.cc)
set_target_properties(te_io_uring_cqe_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_cqe_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_cqe_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_cqe_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_cqe_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_cqe_test>
    )
else()
    add_test(NAME te_io_uring_cqe_test COMMAND te_io_uring_cqe_test)
endif()

add_executable(te_io_uring_io_ring_test io_ring_test.cc)
set_target_properties(te_io_uring_io_ring_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_io_ring_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_io_ring_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_io_ring_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_io_ring_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_io_ring_test>
    )
else()
    add_test(NAME te_io_uring_io_ring_test COMMAND te_io_uring_io_ring_test)
endif()

add_executable(te_io_uring_ops_file_test ops_file_test.cc)
set_target_properties(te_io_uring_ops_file_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_ops_file_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_ops_file_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_ops_file_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_ops_file_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_ops_file_test>
    )
else()
    add_test(NAME te_io_uring_ops_file_test COMMAND te_io_uring_ops_file_test)
endif()

add_executable(te_io_uring_fixed_buffers_test fixed_buffers_test.cc)
set_target_properties(te_io_uring_fixed_buffers_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_fixed_buffers_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_fixed_buffers_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_fixed_buffers_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_fixed_buffers_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_fixed_buffers_test>
    )
else()
    add_test(NAME te_io_uring_fixed_buffers_test COMMAND te_io_uring_fixed_buffers_test)
endif()

add_executable(te_io_uring_fixed_files_test fixed_files_test.cc)
set_target_properties(te_io_uring_fixed_files_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_fixed_files_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_fixed_files_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_fixed_files_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_fixed_files_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_fixed_files_test>
    )
else()
    add_test(NAME te_io_uring_fixed_files_test COMMAND te_io_uring_fixed_files_test)
endif()

add_executable(te_io_uring_ops_control_test ops_control_test.cc)
set_target_properties(te_io_uring_ops_control_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_ops_control_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_ops_control_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_ops_control_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_ops_control_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_ops_control_test>
    )
else()
    add_test(NAME te_io_uring_ops_control_test COMMAND te_io_uring_ops_control_test)
endif()

add_executable(te_io_uring_ops_net_test ops_net_test.cc)
set_target_properties(te_io_uring_ops_net_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_ops_net_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_ops_net_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_ops_net_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_ops_net_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_ops_net_test>
    )
else()
    add_test(NAME te_io_uring_ops_net_test COMMAND te_io_uring_ops_net_test)
endif()

add_executable(te_io_uring_buffer_ring_test buffer_ring_test.cc)
set_target_properties(te_io_uring_buffer_ring_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_buffer_ring_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_buffer_ring_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_buffer_ring_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_buffer_ring_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_buffer_ring_test>
    )
else()
    add_test(NAME te_io_uring_buffer_ring_test COMMAND te_io_uring_buffer_ring_test)
endif()

add_executable(te_io_uring_async_wal_writer_test async_wal_writer_test.cc)
set_target_properties(te_io_uring_async_wal_writer_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_io_uring_async_wal_writer_test PRIVATE te::io_uring)
target_include_directories(te_io_uring_async_wal_writer_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_options(
    te_io_uring_async_wal_writer_test
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)

if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_async_wal_writer_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_async_wal_writer_test>
    )
else()
    add_test(NAME te_io_uring_async_wal_writer_test COMMAND te_io_uring_async_wal_writer_test)
endif()

find_package(Threads REQUIRED)

add_executable(te_io_uring_bench bench/io_uring_bench.cc)
set_target_properties(
    te_io_uring_bench
    PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
)
target_compile_features(te_io_uring_bench PRIVATE cxx_std_17)
target_link_libraries(
    te_io_uring_bench
    PRIVATE
        te::io_uring
        Threads::Threads
)
target_compile_options(
    te_io_uring_bench
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
)
if(TE_IO_URING_ENABLE_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_test(
        NAME te_io_uring_bench_quick
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_io_uring_bench> --quick
    )
else()
    add_test(NAME te_io_uring_bench_quick COMMAND te_io_uring_bench --quick)
endif()
set_tests_properties(te_io_uring_bench_quick PROPERTIES TIMEOUT 30)
