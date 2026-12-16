add_executable(test_contour test_contour.cpp)
target_link_libraries(test_contour PRIVATE contour_lib)
add_test(NAME contour_tests COMMAND test_contour)
nestingalgo_install_test_binary(test_contour)

add_executable(test_negative_ocs_plate test_negative_ocs_plate.cpp)
target_link_libraries(test_negative_ocs_plate PRIVATE contour_lib)
set(NEGATIVE_OCS_GEOMETRY "${CMAKE_CURRENT_BINARY_DIR}/negative_ocs_plate_geometry.json")
add_test(NAME negative_ocs_plate_tests COMMAND test_negative_ocs_plate "${NEGATIVE_OCS_GEOMETRY}")
set_tests_properties(negative_ocs_plate_tests PROPERTIES FIXTURES_SETUP negative_ocs_geometry)
find_program(NEGATIVE_OCS_NODE_EXECUTABLE node)
if(NEGATIVE_OCS_NODE_EXECUTABLE)
    add_test(NAME negative_ocs_plate_editor_tests COMMAND "${NEGATIVE_OCS_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../result_editor/test_negative_ocs_plate.js" "${NEGATIVE_OCS_GEOMETRY}")
    set_tests_properties(negative_ocs_plate_editor_tests PROPERTIES FIXTURES_REQUIRED negative_ocs_geometry)
endif()

add_executable(test_contour_cache_timeout test_contour_cache_timeout.cpp)
target_include_directories(test_contour_cache_timeout PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/contour"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/http/schedule"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/common/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/common"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/3rd"
)
target_link_libraries(test_contour_cache_timeout PRIVATE contour_lib schedule_lib nesting_common_json_lib nesting_3rd_headers spdlog::spdlog_header_only)
add_test(NAME contour_cache_timeout_tests COMMAND test_contour_cache_timeout)
nestingalgo_install_test_binary(test_contour_cache_timeout)

add_executable(test_contour_debug_runner test_contour_debug_runner.cpp)
target_link_libraries(test_contour_debug_runner PRIVATE contour_lib nesting_common_json_lib nesting_3rd_headers spdlog::spdlog_header_only)
nestingalgo_install_test_binary(test_contour_debug_runner)
