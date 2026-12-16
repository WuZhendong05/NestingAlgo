set(CMAKE_BUILD_PARALLEL_LEVEL 8)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.15)
    project(NestingAlgoDaemon)
    set(CMAKE_CXX_STANDARD 20)
    set(NESTINGALGO_STANDALONE_OWNER daemon CACHE INTERNAL "Standalone module owning runtime targets")
endif()

set(NESTINGALGO_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
include("${NESTINGALGO_SOURCE_ROOT}/cmake/NestingAlgoShared.cmake")
nestingalgo_setup_shared_dependencies("${NESTINGALGO_SOURCE_ROOT}")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    if(NOT TARGET spdlog::spdlog_header_only)
        add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/3rd" "${CMAKE_CURRENT_BINARY_DIR}/3rd")
    endif()
endif()

add_executable(nesting_daemon
    daemon_main.cpp
)

target_include_directories(nesting_daemon PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(nesting_daemon PRIVATE nesting_3rd_headers spdlog::spdlog_header_only)

if(WIN32)
    target_link_libraries(nesting_daemon PRIVATE Advapi32)
endif()

if(MSVC)
    target_compile_options(nesting_daemon PRIVATE $<$<CONFIG:Debug>:/Z7>)
endif()

install(TARGETS nesting_daemon
        RUNTIME DESTINATION bin
        CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
    )

if(MSVC)
    install(FILES
        "$<TARGET_PDB_FILE:nesting_daemon>"
        DESTINATION bin
        CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
    )
    target_compile_options(nesting_daemon PRIVATE
        "$<$<CONFIG:Release>:/Zi>"
    )
    target_link_options(nesting_daemon PRIVATE
        "$<$<CONFIG:Release>:/DEBUG>"
    )
endif()