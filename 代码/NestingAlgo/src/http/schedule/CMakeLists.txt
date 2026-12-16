add_library(schedule_lib
    task_version_repository.cpp
    task_scheduler.cpp
    cancel_coordinator.cpp
    snapshot_store.cpp
    process_pool_manager.cpp
    contour_cache_cleaner.cpp
)

target_include_directories(schedule_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
target_link_libraries(schedule_lib PRIVATE nesting_3rd_headers spdlog::spdlog_header_only nesting_common_json_lib)