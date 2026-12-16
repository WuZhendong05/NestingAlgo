add_library(http_lib
    http_server_adapter.cpp
    request_validator.cpp
    request_normalizer.cpp
    metrics_collector.cpp
)

target_include_directories(http_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
target_link_libraries(http_lib PUBLIC schedule_lib PRIVATE nesting_3rd_headers spdlog::spdlog_header_only)
if(TARGET contour_worker)
    add_dependencies(http_lib contour_worker)
endif()
if(TARGET nesting_worker)
    add_dependencies(http_lib nesting_worker)
endif()
if(TARGET projection_worker)
    add_dependencies(http_lib projection_worker)
endif()

set(NESTINGALGO_BUILD_HTTP_RUNTIME ON)
if(DEFINED NESTINGALGO_STANDALONE_OWNER AND NOT NESTINGALGO_STANDALONE_OWNER STREQUAL "http")
    set(NESTINGALGO_BUILD_HTTP_RUNTIME OFF)
endif()

if(NESTINGALGO_BUILD_HTTP_RUNTIME)
    add_executable(http_server
        http_server_main.cpp
    )
    target_include_directories(http_server PRIVATE ${CPPHTTPLIB_INCLUDE_DIR})
    target_include_directories(http_server PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/..")
    target_compile_definitions(http_server PRIVATE CPPHTTPLIB_ZLIB_SUPPORT)
    if(MSVC)
        target_compile_options(http_server PRIVATE /utf-8)
    endif()
    target_link_libraries(http_server PRIVATE http_lib nesting_3rd_headers spdlog::spdlog_header_only ZLIB::ZLIBSTATIC)
    # 附加版本资源（仅 Windows）
    if(MSVC AND DEFINED NESTINGALGO_GENERATED_VERSION_RC)
        target_sources(http_server PRIVATE "${NESTINGALGO_GENERATED_VERSION_RC}")
    elseif(MSVC AND EXISTS "${NESTINGALGO_SOURCE_ROOT}/version.rc.in")
        set(_ver_rc_out "${CMAKE_CURRENT_BINARY_DIR}/version.rc")
        configure_file("${NESTINGALGO_SOURCE_ROOT}/version.rc.in" "${_ver_rc_out}" @ONLY)
        target_sources(http_server PRIVATE "${_ver_rc_out}")
    endif()
endif()