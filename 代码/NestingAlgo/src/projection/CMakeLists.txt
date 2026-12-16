set(CMAKE_BUILD_PARALLEL_LEVEL 8)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.15)
    project(NestingAlgoProjection)
    set(CMAKE_CXX_STANDARD 20)
    set(NESTINGALGO_STANDALONE_OWNER projection CACHE INTERNAL "Standalone module owning runtime targets")
    # 独立构建时设置版本与公司信息
    set(COMPANY_NAME "zicus" CACHE STRING "Company name for version info")
    set(VERSION "0.8.0" CACHE STRING "Product version")
    string(REPLACE "." "," VERSION_COMMA "${VERSION}")
    set(RC_FILE_DESCRIPTION "NestingAlgo Projection Worker" CACHE STRING "File description for version info")
    set(RC_INTERNAL_NAME "projection_worker" CACHE STRING "Internal name for version info")
    set(RC_ORIGINAL_FILENAME "projection_worker.exe" CACHE STRING "Original filename for version info")
endif()

set(NESTINGALGO_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
include("${NESTINGALGO_SOURCE_ROOT}/cmake/NestingAlgoShared.cmake")
nestingalgo_setup_shared_dependencies("${NESTINGALGO_SOURCE_ROOT}")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    if(NOT TARGET svgnest_cpp_migrated_lib)
        add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/common" "${CMAKE_CURRENT_BINARY_DIR}/common")
    endif()
endif()

add_library(projection_lib
    projection_worker_main.cpp
    result_assembler.cpp
    result_validator.cpp
    sheet_artifact_export.cpp
    svg_preview.cpp
)

target_include_directories(projection_lib PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(projection_lib PRIVATE
    svgnest_cpp_migrated_lib
    svgnest_3rd_lib
    nesting_3rd_headers
    spdlog::spdlog_header_only
)

set(NESTINGALGO_BUILD_PROJECTION_RUNTIME ON)
if(DEFINED NESTINGALGO_STANDALONE_OWNER AND NOT NESTINGALGO_STANDALONE_OWNER STREQUAL "projection")
    set(NESTINGALGO_BUILD_PROJECTION_RUNTIME OFF)
endif()

if(NESTINGALGO_BUILD_PROJECTION_RUNTIME)
    add_executable(projection_worker
        projection_worker_process_main.cpp
    )
    target_include_directories(projection_worker PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(projection_worker PRIVATE
        projection_lib
        nesting_common_json_lib
        nesting_3rd_headers
        spdlog::spdlog_header_only
    )
    if(MSVC)
        target_compile_options(projection_worker PRIVATE $<$<CONFIG:Debug>:/Z7>)
    endif()
    # 附加版本资源（仅 Windows）
    if(MSVC AND DEFINED NESTINGALGO_GENERATED_VERSION_RC)
        target_sources(projection_worker PRIVATE "${NESTINGALGO_GENERATED_VERSION_RC}")
    elseif(MSVC AND EXISTS "${NESTINGALGO_SOURCE_ROOT}/version.rc.in")
        set(_ver_rc_out "${CMAKE_CURRENT_BINARY_DIR}/version.rc")
        configure_file("${NESTINGALGO_SOURCE_ROOT}/version.rc.in" "${_ver_rc_out}" @ONLY)
        target_sources(projection_worker PRIVATE "${_ver_rc_out}")
    endif()
endif()

install(TARGETS projection_lib
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
        CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
    )

if(TARGET projection_worker)
    install(TARGETS projection_worker
            RUNTIME DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
    if(MSVC)
        install(FILES
            "$<TARGET_PDB_FILE:projection_worker>"
            DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
        target_compile_options(projection_worker PRIVATE
            "$<$<CONFIG:Release>:/Zi>"
        )
        target_link_options(projection_worker PRIVATE
            "$<$<CONFIG:Release>:/DEBUG>"
        )
    endif()
endif()