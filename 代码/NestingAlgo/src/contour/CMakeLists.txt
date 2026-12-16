set(CMAKE_BUILD_PARALLEL_LEVEL 8)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.15)
    project(NestingAlgoContour)
    set(CMAKE_CXX_STANDARD 20)
    set(NESTINGALGO_STANDALONE_OWNER contour CACHE INTERNAL "Standalone module owning runtime targets")
    # 独立构建时设置版本与公司信息
    set(COMPANY_NAME "zicus" CACHE STRING "Company name for version info")
    set(VERSION "0.8.0" CACHE STRING "Product version")
    string(REPLACE "." "," VERSION_COMMA "${VERSION}")
    set(RC_FILE_DESCRIPTION "NestingAlgo Contour Worker" CACHE STRING "File description for version info")
    set(RC_INTERNAL_NAME "contour_worker" CACHE STRING "Internal name for version info")
    set(RC_ORIGINAL_FILENAME "contour_worker.exe" CACHE STRING "Original filename for version info")
endif()

set(NESTINGALGO_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
include("${NESTINGALGO_SOURCE_ROOT}/cmake/NestingAlgoShared.cmake")
nestingalgo_setup_shared_dependencies("${NESTINGALGO_SOURCE_ROOT}")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    if(NOT TARGET svgnest_cpp_migrated_lib)
        add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/common" "${CMAKE_CURRENT_BINARY_DIR}/common")
    endif()
endif()

add_library(contour_lib
    contour_worker_main.cpp
    contour_cache_store.cpp
    dxf_source_loader.cpp
    dxf_parser_adapter.cpp
    topology_builder.cpp
    curve_discretizer.cpp
    contour_normalizer.cpp
    compact_contour_serializer.cpp
    entity_dedup.cpp
    entity_intersect_truncate.cpp
    entity_gap_close.cpp
)
set(NESTINGALGO_BUILD_CONTOUR_RUNTIME ON)
if(DEFINED NESTINGALGO_STANDALONE_OWNER AND NOT NESTINGALGO_STANDALONE_OWNER STREQUAL "contour")
    set(NESTINGALGO_BUILD_CONTOUR_RUNTIME OFF)
endif()

if(NESTINGALGO_BUILD_CONTOUR_RUNTIME)
    add_executable(contour_worker
        contour_worker_process_main.cpp
    )
    target_include_directories(contour_worker PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    # 附加版本资源（仅 Windows）
    if(MSVC AND DEFINED NESTINGALGO_GENERATED_VERSION_RC)
        target_sources(contour_worker PRIVATE "${NESTINGALGO_GENERATED_VERSION_RC}")
    elseif(MSVC AND EXISTS "${NESTINGALGO_SOURCE_ROOT}/version.rc.in")
        set(_ver_rc_out "${CMAKE_CURRENT_BINARY_DIR}/version.rc")
        configure_file("${NESTINGALGO_SOURCE_ROOT}/version.rc.in" "${_ver_rc_out}" @ONLY)
        target_sources(contour_worker PRIVATE "${_ver_rc_out}")
    endif()
endif()

target_include_directories(contour_lib PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(contour_lib PRIVATE nesting_3rd_headers spdlog::spdlog_header_only svgnest_cpp_migrated_lib nesting_common_json_lib)

if(TARGET contour_worker)
    target_link_libraries(contour_worker PRIVATE contour_lib nesting_3rd_headers spdlog::spdlog_header_only)
endif()

add_executable(preprocess_test preprocess_test_main.cpp)
target_include_directories(preprocess_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(preprocess_test PRIVATE contour_lib nesting_3rd_headers spdlog::spdlog_header_only)

# dxf_contour_checker: build via tools/dxf_contour_checker (standalone /MT), not main NestingAlgo.

add_executable(semantic_roundtrip_test semantic_roundtrip_test_main.cpp)
target_include_directories(semantic_roundtrip_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(semantic_roundtrip_test PRIVATE projection_lib contour_lib nesting_3rd_headers spdlog::spdlog_header_only)

install(TARGETS contour_lib
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
        CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
    )

if(TARGET contour_worker)
    install(TARGETS contour_worker
            RUNTIME DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
    if(MSVC)
        install(FILES
            "$<TARGET_PDB_FILE:contour_worker>"
            DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
    endif()
    # Release生成PDB
    if(MSVC)
        target_compile_options(contour_worker PRIVATE 
            "$<$<CONFIG:Release>:/Zi>"
        )
        target_link_options(contour_worker PRIVATE 
            "$<$<CONFIG:Release>:/DEBUG>"
        )
    endif()
endif()
