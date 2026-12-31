cmake_minimum_required(VERSION 3.24)

project(UnlimitedSummons VERSION 1.0.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "UnlimitedSummons targets Windows / Skyrim SE 1.7.104 only.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "UnlimitedSummons must be built as x64.")
endif()

add_library(UnlimitedSummons SHARED src/main.cpp)

set_target_properties(UnlimitedSummons PROPERTIES
    OUTPUT_NAME "UnlimitedSummons"
    PREFIX ""
    SUFFIX ".dll"
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded"
)

target_compile_definitions(UnlimitedSummons PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

if(MSVC)
    target_compile_options(UnlimitedSummons PRIVATE
        /W4
        /WX
        /permissive-
        /EHsc
        /utf-8
    )
    target_link_options(UnlimitedSummons PRIVATE
        /INCREMENTAL:NO
    )
endif()

target_link_libraries(UnlimitedSummons PRIVATE kernel32)
