cmake_minimum_required(VERSION 3.15)
project(NestingAlgoSrc)
set(CMAKE_CXX_STANDARD 20)

# ============================================================
# 全局版本与公司信息（所有子模块共享）
# ============================================================
set(COMPANY_NAME "zicus" CACHE STRING "Company name for version info")
set(VERSION "0.8.0" CACHE STRING "Product version")

# 将 VERSION (如 "0.8.0") 转换为逗号分隔形式 (如 "0,8,0") 供 .rc 使用
string(REPLACE "." "," VERSION_COMMA "${VERSION}")

# 版本资源文件描述信息
set(RC_FILE_DESCRIPTION "NestingAlgo CNC Nesting Algorithm Service" CACHE STRING "File description for version info")
set(RC_INTERNAL_NAME "NestingAlgo" CACHE STRING "Internal name for version info")
set(RC_ORIGINAL_FILENAME "NestingAlgo.exe" CACHE STRING "Original filename for version info")

# 配置版本资源文件（仅 Windows/MSVC）
if(MSVC)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/version.rc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/version.rc"
        @ONLY
    )
    # 缓存生成的 version.rc 路径供各子模块使用
    set(NESTINGALGO_GENERATED_VERSION_RC "${CMAKE_CURRENT_BINARY_DIR}/version.rc" CACHE INTERNAL "Path to generated version.rc")
endif()

set(NESTINGALGO_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
set(NESTINGALGO_OUTPUT_ROOT "${CMAKE_CURRENT_BINARY_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${NESTINGALGO_OUTPUT_ROOT}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${NESTINGALGO_OUTPUT_ROOT}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${NESTINGALGO_OUTPUT_ROOT}")
set(CMAKE_PDB_OUTPUT_DIRECTORY "${NESTINGALGO_OUTPUT_ROOT}")
set(CMAKE_COMPILE_PDB_OUTPUT_DIRECTORY "${NESTINGALGO_OUTPUT_ROOT}")
if(MSVC)
    add_compile_options(/FS)
endif()
include("${NESTINGALGO_SOURCE_ROOT}/cmake/NestingAlgoShared.cmake")
nestingalgo_setup_shared_dependencies("${NESTINGALGO_SOURCE_ROOT}")

add_subdirectory(3rd)
add_subdirectory(common)

if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/projection")
    add_subdirectory(projection)
else()
    message(WARNING "Projection module not found. Skipping projection build.")
endif()

if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/http")
    add_subdirectory(http)
else()
    message(WARNING "HTTP server dependencies not found. Skipping HTTP server build.")
endif()

if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/contour")
    add_subdirectory(contour)
else()
    message(WARNING "Contour dependencies not found. Skipping contour build.")
endif()

if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/nesting")
    add_subdirectory(nesting)
else()
    message(WARNING "Nesting dependencies not found. Skipping nesting build.")
endif()

if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/daemon")
    add_subdirectory(daemon)
else()
    message(WARNING "Daemon module not found. Skipping daemon build.")
endif()

# No build for result_editor (static web assets)
