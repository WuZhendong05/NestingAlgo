set(CMAKE_BUILD_PARALLEL_LEVEL 8)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.15)
    project(NestingAlgoHttp)
    set(CMAKE_CXX_STANDARD 20)
    set(NESTINGALGO_STANDALONE_OWNER http CACHE INTERNAL "Standalone module owning runtime targets")
    # 独立构建时设置版本与公司信息
    set(COMPANY_NAME "zicus" CACHE STRING "Company name for version info")
    set(VERSION "0.8.0" CACHE STRING "Product version")
    string(REPLACE "." "," VERSION_COMMA "${VERSION}")
    set(RC_FILE_DESCRIPTION "NestingAlgo HTTP Server" CACHE STRING "File description for version info")
    set(RC_INTERNAL_NAME "http_server" CACHE STRING "Internal name for version info")
    set(RC_ORIGINAL_FILENAME "http_server.exe" CACHE STRING "Original filename for version info")
endif()

set(NESTINGALGO_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
include("${NESTINGALGO_SOURCE_ROOT}/cmake/NestingAlgoShared.cmake")
nestingalgo_setup_shared_dependencies("${NESTINGALGO_SOURCE_ROOT}")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    if(NOT TARGET svgnest_cpp_migrated_lib)
        add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/common" "${CMAKE_CURRENT_BINARY_DIR}/common")
    endif()
    if(NOT TARGET contour_worker)
        add_subdirectory("${NESTINGALGO_SOURCE_ROOT}/contour" "${CMAKE_CURRENT_BINARY_DIR}/contour")
    endif()
endif()

if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/schedule")
    add_subdirectory(schedule)
else()
    message(WARNING "HTTP schedule submodule not found. Skipping schedule build.")
endif()

if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/http")
    add_subdirectory(http)
else()
    message(WARNING "HTTP submodule not found. Skipping HTTP build.")
endif()

if(TARGET http_lib)
    install(TARGETS http_lib
            ARCHIVE DESTINATION lib
            LIBRARY DESTINATION lib
            RUNTIME DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
endif()

if(TARGET http_server)
    install(TARGETS http_server
            RUNTIME DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
    if(MSVC)
        install(FILES
            "$<TARGET_PDB_FILE:http_server>"
            DESTINATION bin
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
    endif()
    # Release生成PDB
    if(MSVC)
        target_compile_options(http_server PRIVATE 
            "$<$<CONFIG:Release>:/Zi>"
        )
        target_link_options(http_server PRIVATE 
            "$<$<CONFIG:Release>:/DEBUG>"
        )
    endif()
endif()