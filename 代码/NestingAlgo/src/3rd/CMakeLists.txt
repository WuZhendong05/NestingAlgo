if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.15)
    project(NestingAlgoThirdParty)
    set(CMAKE_CXX_STANDARD 20)
endif()

nestingalgo_unpack_archive_if_needed("${CMAKE_CURRENT_SOURCE_DIR}/spdlog-1.17.0.zip" "${CMAKE_CURRENT_SOURCE_DIR}/spdlog-1.17.0" "CMakeLists.txt")
nestingalgo_unpack_archive_if_needed("${CMAKE_CURRENT_SOURCE_DIR}/zlib-1.3.2.zip" "${CMAKE_CURRENT_SOURCE_DIR}/zlib-1.3.2" "CMakeLists.txt")

if(NOT TARGET spdlog::spdlog_header_only)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/spdlog-1.17.0/CMakeLists.txt")
        message(FATAL_ERROR "spdlog source tree not found at ${CMAKE_CURRENT_SOURCE_DIR}/spdlog-1.17.0")
    endif()

    set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_EXAMPLE_HO OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_TESTS_HO OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_WARNINGS OFF CACHE BOOL "" FORCE)
    set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)

    add_subdirectory(spdlog-1.17.0 EXCLUDE_FROM_ALL)
endif()

if(NOT TARGET svgnest_3rd_lib)
    add_library(svgnest_3rd_lib
        SVGNest/svgnest_geometry.cpp
        SVGNest/svgnest_engine.cpp
    )
    target_include_directories(svgnest_3rd_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/SVGNest")
endif()

if(NOT TARGET ZLIB::ZLIBSTATIC)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/zlib-1.3.2/CMakeLists.txt")
        message(FATAL_ERROR "zlib source tree not found at ${CMAKE_CURRENT_SOURCE_DIR}/zlib-1.3.2")
    endif()

    set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_MINIZIP OFF CACHE BOOL "" FORCE)
    set(ZLIB_INSTALL OFF CACHE BOOL "" FORCE)

    add_subdirectory(zlib-1.3.2 EXCLUDE_FROM_ALL)
endif()