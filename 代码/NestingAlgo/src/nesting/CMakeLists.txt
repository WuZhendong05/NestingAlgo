set(CMAKE_BUILD_PARALLEL_LEVEL 8)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    # standalone 模式：定义默认版本信息
    set(COMPANY_NAME "zicus")
    set(VERSION "0.8.0")
    string(REPLACE "." "," VERSION_COMMA "${VERSION}")
    cmake_minimum_required(VERSION 3.15)
    project(NestingAlgoNesting VERSION ${VERSION})
    set(CMAKE_CXX_STANDARD 20)
    set(NESTINGALGO_STANDALONE_OWNER nesting CACHE INTERNAL "Standalone module owning runtime targets")
endif()

set(NESTINGALGO_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
include("${NESTINGALGO_SOURCE_ROOT}/cmake/NestingAlgoShared.cmake")
nestingalgo_setup_shared_dependencies("${NESTINGALGO_SOURCE_ROOT}")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    if(NOT TARGET svgnest_cpp_migrated_lib)
        add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/common" "${CMAKE_CURRENT_BINARY_DIR}/common")
    endif()
endif()

add_library(nesting_lib
    nesting_worker_main.cpp
    domain/task_context_builder.cpp
    solver/libnest2d_engine.cpp
    geometry/contour_reference_loader.cpp
    geometry/nesting_ring_filter.cpp
    business/order_precheck.cpp
    business/min_sheet_estimator.cpp
    business/tail_sheet_trimmer.cpp
    geometry/nfp_cache_manager.cpp
    constraint/placement_geometry.cpp
    solver/placement_engine.cpp
    constraint/hole_nesting_engine.cpp
    repair/refill_coordinator.cpp
    geometry/svgnest_preprocessor.cpp
    solver/pixel_rasterizer.cpp
    solver/sa_orchestrator.cpp
    solver/physics_compactor.cpp
)
set_target_properties(nesting_lib PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib/$<CONFIG>")
target_include_directories(nesting_lib PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(nesting_lib PRIVATE svgnest_cpp_migrated_lib nesting_libnest2d_dep)
target_link_libraries(nesting_lib PRIVATE nesting_3rd_headers spdlog::spdlog_header_only)
if(MSVC)
    target_compile_options(nesting_lib PRIVATE /FS $<$<CONFIG:Debug>:/Z7> $<$<CONFIG:RelWithDebInfo>:/Z7>)
endif()

set(NESTINGALGO_BUILD_NESTING_RUNTIME ON)
if(DEFINED NESTINGALGO_STANDALONE_OWNER AND NOT NESTINGALGO_STANDALONE_OWNER STREQUAL "nesting")
    set(NESTINGALGO_BUILD_NESTING_RUNTIME OFF)
endif()

if(NESTINGALGO_BUILD_NESTING_RUNTIME)
    if(MSVC)
        # 配置版本资源文件（仅 Windows）
        configure_file(
            "${NESTINGALGO_SOURCE_ROOT}/version.rc.in"
            "${CMAKE_CURRENT_BINARY_DIR}/version.rc"
            @ONLY
        )
    endif()
    add_executable(nesting_worker
        nesting_worker_process_main.cpp
    )
    if(MSVC)
        target_sources(nesting_worker PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/version.rc")
    endif()
    target_include_directories(nesting_worker PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(nesting_worker PRIVATE nesting_lib nesting_common_json_lib nesting_3rd_headers spdlog::spdlog_header_only)
    if(MSVC)
        target_compile_options(nesting_worker PRIVATE /FS $<$<CONFIG:Debug>:/Z7>)
    endif()
endif()

install(TARGETS nesting_lib
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
        CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
    )

if(TARGET nesting_worker)
    install(TARGETS nesting_worker
            RUNTIME DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
    if(MSVC)
        install(FILES
            "$<TARGET_PDB_FILE:nesting_worker>"
            DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
    endif()
    # Release生成PDB
    if(MSVC)
        target_compile_options(nesting_worker PRIVATE 
            "$<$<CONFIG:Release>:/Zi>"
        )
        target_link_options(nesting_worker PRIVATE 
            "$<$<CONFIG:Release>:/DEBUG>"
        )
    endif()
endif()