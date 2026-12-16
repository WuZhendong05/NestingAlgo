if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.15)
    project(NestingAlgoCommon)
    set(CMAKE_CXX_STANDARD 20)
endif()

set(NESTINGALGO_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
include("${NESTINGALGO_SOURCE_ROOT}/cmake/NestingAlgoShared.cmake")
nestingalgo_setup_shared_dependencies("${NESTINGALGO_SOURCE_ROOT}")

if(NOT TARGET svgnest_3rd_lib)
    add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/3rd" "${CMAKE_CURRENT_BINARY_DIR}/3rd")
endif()

if(NOT TARGET svgnest_cpp_migrated_lib)
    add_library(svgnest_cpp_migrated_lib
        core/svgnest_preprocessor.cpp
        core/outer_contour_extractor.cpp
    )
    target_include_directories(svgnest_cpp_migrated_lib PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(svgnest_cpp_migrated_lib PRIVATE svgnest_3rd_lib)
    target_compile_definitions(svgnest_cpp_migrated_lib PUBLIC NESTING_WITH_SVGNEST_CPP_MIGRATED=1)
endif()

if(NOT TARGET nesting_common_json_lib)
    add_library(nesting_common_json_lib
        core/business_result_json.cpp
        core/contour_cache_index.cpp
    )
    target_include_directories(nesting_common_json_lib PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(nesting_common_json_lib PRIVATE nesting_3rd_headers spdlog::spdlog_header_only)
endif()