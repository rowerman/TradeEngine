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
