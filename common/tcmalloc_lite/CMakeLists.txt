cmake_minimum_required(VERSION 3.20)
project(te_tcmalloc_lite VERSION 0.1.0 DESCRIPTION "Lightweight tcmalloc implementation" LANGUAGES CXX)

option(TE_TCMALLOC_LITE_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(TE_TCMALLOC_LITE_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(TE_TCMALLOC_LITE_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(TE_TCMALLOC_LITE_BUILD_TESTS "Build te_tcmalloc_lite tests when embedded in another project" OFF)

if(TE_TCMALLOC_LITE_ENABLE_ASAN AND TE_TCMALLOC_LITE_ENABLE_TSAN)
    message(FATAL_ERROR
        "TE_TCMALLOC_LITE_ENABLE_ASAN and TE_TCMALLOC_LITE_ENABLE_TSAN cannot be enabled together")
endif()

set(TE_TCMALLOC_LITE_SANITIZER_COMPILE_OPTIONS "")
set(TE_TCMALLOC_LITE_SANITIZER_LINK_OPTIONS "")

if(TE_TCMALLOC_LITE_ENABLE_ASAN)
    list(APPEND TE_TCMALLOC_LITE_SANITIZER_COMPILE_OPTIONS
        -fsanitize=address
        -fno-omit-frame-pointer
    )
    list(APPEND TE_TCMALLOC_LITE_SANITIZER_LINK_OPTIONS -fsanitize=address)
endif()
if(TE_TCMALLOC_LITE_ENABLE_TSAN)
    list(APPEND TE_TCMALLOC_LITE_SANITIZER_COMPILE_OPTIONS
        -fsanitize=thread
        -fno-omit-frame-pointer
    )
    list(APPEND TE_TCMALLOC_LITE_SANITIZER_LINK_OPTIONS -fsanitize=thread)
endif()
if(TE_TCMALLOC_LITE_ENABLE_UBSAN)
    list(APPEND TE_TCMALLOC_LITE_SANITIZER_COMPILE_OPTIONS
        -fsanitize=undefined
        -fno-omit-frame-pointer
    )
    list(APPEND TE_TCMALLOC_LITE_SANITIZER_LINK_OPTIONS -fsanitize=undefined)
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

add_library(te_tcmalloc_lite_sanitizers INTERFACE)
if(TE_TCMALLOC_LITE_SANITIZER_COMPILE_OPTIONS)
    target_compile_options(
        te_tcmalloc_lite_sanitizers
        INTERFACE
            ${TE_TCMALLOC_LITE_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_tcmalloc_lite_sanitizers
        INTERFACE
            ${TE_TCMALLOC_LITE_SANITIZER_LINK_OPTIONS}
    )
endif()

add_library(te_tcmalloc_lite STATIC
    src/central_cache.cc
    src/page_cache.cc
    src/pmr_resource.cc
    src/system_alloc.cc
    src/tcmalloc_lite.cc
    src/thread_cache.cc
)
add_library(te::tcmalloc_lite ALIAS te_tcmalloc_lite)
set_target_properties(te_tcmalloc_lite PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(te_tcmalloc_lite PUBLIC cxx_std_17)
target_compile_options(te_tcmalloc_lite PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_include_directories(te_tcmalloc_lite
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(
    te_tcmalloc_lite
    PUBLIC
        Threads::Threads
        $<BUILD_INTERFACE:te_tcmalloc_lite_sanitizers>
)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    include(CTest)
endif()
if((CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
    OR TE_TCMALLOC_LITE_BUILD_TESTS)
    add_subdirectory(tests)
endif()
