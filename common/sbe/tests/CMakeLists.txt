add_executable(te_sbe_smoke_test smoke_test.cc)
set_target_properties(
    te_sbe_smoke_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_smoke_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_smoke_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_smoke_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_smoke_test COMMAND te_sbe_smoke_test)

add_executable(te_sbe_endian_test endian_test.cc)
set_target_properties(
    te_sbe_endian_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_endian_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_endian_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_endian_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_endian_test COMMAND te_sbe_endian_test)

add_executable(te_sbe_message_header_test message_header_test.cc)
set_target_properties(
    te_sbe_message_header_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_message_header_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_message_header_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_message_header_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_message_header_test COMMAND te_sbe_message_header_test)

add_executable(te_sbe_fixed_block_test fixed_block_test.cc)
set_target_properties(
    te_sbe_fixed_block_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_fixed_block_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_fixed_block_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_fixed_block_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_fixed_block_test COMMAND te_sbe_fixed_block_test)

add_executable(te_sbe_fields_test fields_test.cc)
set_target_properties(
    te_sbe_fields_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_fields_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_fields_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_fields_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_fields_test COMMAND te_sbe_fields_test)

add_executable(te_sbe_bit_set_test bit_set_test.cc)
set_target_properties(
    te_sbe_bit_set_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_bit_set_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_bit_set_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_bit_set_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_bit_set_test COMMAND te_sbe_bit_set_test)

add_executable(te_sbe_repeating_group_test repeating_group_test.cc)
set_target_properties(
    te_sbe_repeating_group_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_repeating_group_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_repeating_group_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_repeating_group_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_repeating_group_test COMMAND te_sbe_repeating_group_test)

add_executable(te_sbe_var_data_test var_data_test.cc)
set_target_properties(
    te_sbe_var_data_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_var_data_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_var_data_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_var_data_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_var_data_test COMMAND te_sbe_var_data_test)

add_executable(te_sbe_schema_evolution_test schema_evolution_test.cc)
set_target_properties(
    te_sbe_schema_evolution_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_schema_evolution_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_schema_evolution_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_schema_evolution_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_schema_evolution_test COMMAND te_sbe_schema_evolution_test)

add_executable(te_sbe_schema_dispatch_test schema_dispatch_test.cc)
set_target_properties(
    te_sbe_schema_dispatch_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_schema_dispatch_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_schema_dispatch_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_schema_dispatch_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_schema_dispatch_test COMMAND te_sbe_schema_dispatch_test)

add_executable(te_sbe_crc32c_test crc32c_test.cc)
set_target_properties(
    te_sbe_crc32c_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_crc32c_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_crc32c_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_crc32c_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_crc32c_test COMMAND te_sbe_crc32c_test)

add_executable(te_sbe_envelope_test envelope_test.cc)
set_target_properties(
    te_sbe_envelope_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_envelope_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_envelope_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_envelope_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_envelope_test COMMAND te_sbe_envelope_test)

add_executable(te_sbe_batch_frame_test batch_frame_test.cc)
set_target_properties(
    te_sbe_batch_frame_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_batch_frame_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_batch_frame_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_batch_frame_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_batch_frame_test COMMAND te_sbe_batch_frame_test)

add_executable(te_sbe_fuzz_decode_test fuzz_decode_test.cc)
set_target_properties(
    te_sbe_fuzz_decode_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
)
target_link_libraries(te_sbe_fuzz_decode_test PRIVATE te::sbe)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_sbe_fuzz_decode_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_sbe_fuzz_decode_test
        PRIVATE
            ${TE_SBE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_test(NAME te_sbe_fuzz_decode_test COMMAND te_sbe_fuzz_decode_test)

set(_te_sbe_gateway_include_dir
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../trade_engine/gateway/include")
set(_te_sbe_trading_common_include_dir
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../trade_engine/trading_common/include")
if(IS_DIRECTORY "${_te_sbe_gateway_include_dir}"
   AND IS_DIRECTORY "${_te_sbe_trading_common_include_dir}")
    add_executable(te_sbe_gateway_wire_compare_test
        gateway_wire_compare_test.cc)
    set_target_properties(
        te_sbe_gateway_wire_compare_test
        PROPERTIES
            CXX_EXTENSIONS OFF
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
    )
    target_link_libraries(te_sbe_gateway_wire_compare_test PRIVATE te::sbe)
    target_include_directories(
        te_sbe_gateway_wire_compare_test
        SYSTEM PRIVATE
            "${_te_sbe_gateway_include_dir}"
            "${_te_sbe_trading_common_include_dir}"
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(
            te_sbe_gateway_wire_compare_test
            PRIVATE
                -Wall
                -Wextra
                -Wpedantic
                -Werror
                ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
        )
        target_link_options(
            te_sbe_gateway_wire_compare_test
            PRIVATE
                ${TE_SBE_SANITIZER_LINK_OPTIONS}
        )
    endif()

    add_test(NAME te_sbe_gateway_wire_compare_test
        COMMAND te_sbe_gateway_wire_compare_test)

    add_executable(te_sbe_bench bench/sbe_bench.cc)
    set_target_properties(
        te_sbe_bench
        PROPERTIES
            CXX_EXTENSIONS OFF
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
    )
    target_link_libraries(te_sbe_bench PRIVATE te::sbe)
    target_include_directories(
        te_sbe_bench
        SYSTEM PRIVATE
            "${_te_sbe_gateway_include_dir}"
            "${_te_sbe_trading_common_include_dir}"
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(
            te_sbe_bench
            PRIVATE
                -Wall
                -Wextra
                -Wpedantic
                -Werror
                ${TE_SBE_SANITIZER_COMPILE_OPTIONS}
        )
        target_link_options(
            te_sbe_bench
            PRIVATE
                ${TE_SBE_SANITIZER_LINK_OPTIONS}
        )
    endif()
endif()
