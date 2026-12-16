cmake_minimum_required(VERSION 3.15)

# Must be set before project(); MSVC is not defined yet so do not guard with if(MSVC).
# Static CRT: single exe without VCRUNTIME/MSVCP DLLs. Ignored on non-MSVC generators.
cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(DxfContourChecker LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Repo source root: tools/dxf_contour_checker -> ../../src
get_filename_component(NESTINGALGO_SOURCE_ROOT
    "${CMAKE_CURRENT_LIST_DIR}/../../src" ABSOLUTE)

include("${NESTINGALGO_SOURCE_ROOT}/cmake/NestingAlgoShared.cmake")
nestingalgo_setup_shared_dependencies("${NESTINGALGO_SOURCE_ROOT}")

add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/3rd"
    "${CMAKE_CURRENT_BINARY_DIR}/3rd")
add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/common"
    "${CMAKE_CURRENT_BINARY_DIR}/common")

set(CONTOUR_DIR "${NESTINGALGO_SOURCE_ROOT}/contour")

# Same source list as src/contour/CMakeLists.txt contour_lib (duplicated by design).
add_library(contour_lib STATIC
    "${CONTOUR_DIR}/contour_worker_main.cpp"
    "${CONTOUR_DIR}/contour_cache_store.cpp"
    "${CONTOUR_DIR}/dxf_source_loader.cpp"
    "${CONTOUR_DIR}/dxf_parser_adapter.cpp"
    "${CONTOUR_DIR}/topology_builder.cpp"
    "${CONTOUR_DIR}/curve_discretizer.cpp"
    "${CONTOUR_DIR}/contour_normalizer.cpp"
    "${CONTOUR_DIR}/compact_contour_serializer.cpp"
    "${CONTOUR_DIR}/entity_dedup.cpp"
    "${CONTOUR_DIR}/entity_intersect_truncate.cpp"
    "${CONTOUR_DIR}/entity_gap_close.cpp"
)
target_include_directories(contour_lib PRIVATE "${CONTOUR_DIR}")
target_link_libraries(contour_lib PRIVATE
    nesting_3rd_headers
    spdlog::spdlog_header_only
    svgnest_cpp_migrated_lib
    nesting_common_json_lib
)

add_executable(dxf_contour_checker
    "${CONTOUR_DIR}/dxf_contour_checker_main.cpp"
)
target_include_directories(dxf_contour_checker PRIVATE "${CONTOUR_DIR}")
target_link_libraries(dxf_contour_checker PRIVATE
    contour_lib
    nesting_3rd_headers
    spdlog::spdlog_header_only
)

set_target_properties(dxf_contour_checker PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}/bin"
)
