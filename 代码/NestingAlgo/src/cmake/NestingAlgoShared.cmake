include_guard(GLOBAL)

function(nestingalgo_unpack_archive_if_needed archive_path destination_dir marker_path)
    if(EXISTS "${destination_dir}/${marker_path}")
        return()
    endif()

    if(NOT EXISTS "${archive_path}")
        message(FATAL_ERROR "Archive not found at ${archive_path}")
    endif()

    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E tar tf "${archive_path}"
        RESULT_VARIABLE archive_list_result
        OUTPUT_VARIABLE archive_list_output
        ERROR_VARIABLE archive_list_error
    )
    if(NOT archive_list_result EQUAL 0)
        message(FATAL_ERROR "Failed to inspect ${archive_path}: ${archive_list_error}${archive_list_output}")
    endif()

    string(REPLACE "\r" "" archive_list_output "${archive_list_output}")
    string(REGEX MATCHALL "[^\n]+" archive_entries "${archive_list_output}")
    set(top_level_components "")
    set(has_root_file FALSE)
    foreach(entry IN LISTS archive_entries)
        if(entry STREQUAL "")
            continue()
        endif()

        string(REGEX MATCH "^([^/]+)/" entry_folder_match "${entry}")
        if(entry_folder_match)
            list(APPEND top_level_components "${CMAKE_MATCH_1}")
        else()
            set(has_root_file TRUE)
        endif()
    endforeach()

    list(REMOVE_DUPLICATES top_level_components)
    list(LENGTH top_level_components top_level_count)
    get_filename_component(destination_leaf "${destination_dir}" NAME)
    set(extract_working_dir "${destination_dir}")
    if(top_level_count EQUAL 1 AND NOT has_root_file)
        list(GET top_level_components 0 single_top_level)
        if(single_top_level STREQUAL destination_leaf)
            get_filename_component(extract_working_dir "${destination_dir}" DIRECTORY)
        endif()
    endif()

    if(EXISTS "${destination_dir}")
        file(REMOVE_RECURSE "${destination_dir}")
    endif()
    file(MAKE_DIRECTORY "${extract_working_dir}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E tar xf "${archive_path}"
        WORKING_DIRECTORY "${extract_working_dir}"
        RESULT_VARIABLE archive_extract_result
        OUTPUT_VARIABLE archive_extract_output
        ERROR_VARIABLE archive_extract_error
    )
    if(NOT archive_extract_result EQUAL 0)
        message(FATAL_ERROR "Failed to extract ${archive_path} into ${destination_dir}: ${archive_extract_error}${archive_extract_output}")
    endif()

    if(NOT EXISTS "${destination_dir}/${marker_path}")
        message(FATAL_ERROR "Failed to extract ${archive_path}: expected ${destination_dir}/${marker_path}")
    endif()
endfunction()

macro(nestingalgo_setup_shared_dependencies source_root)
    if(NOT TARGET nesting_3rd_headers)
        add_library(nesting_3rd_headers INTERFACE)
        target_include_directories(nesting_3rd_headers INTERFACE "${source_root}/3rd")
    endif()

    option(NESTINGALGO_DEBUG_VIEW "Enable Boost.Geometry debug visualization" OFF)

    if(NESTINGALGO_DEBUG_VIEW)
        find_package(Boost REQUIRED)
        target_include_directories(nesting_3rd_headers INTERFACE ${Boost_INCLUDE_DIRS})
        target_link_libraries(nesting_3rd_headers INTERFACE ${Boost_LIBRARIES})
        target_compile_definitions(nesting_3rd_headers INTERFACE ZK_DEBUG_VIEW)
        message(STATUS "NESTINGALGO_DEBUG_VIEW enabled — Boost found at ${Boost_INCLUDE_DIRS}")
    else()
        message(STATUS "NESTINGALGO_DEBUG_VIEW disabled — Boost not required")
    endif()

    set(LIBNEST2D_SOURCE_DIR "${source_root}/3rd/libnest2d" CACHE PATH "Local libnest2d source tree" FORCE)
    unset(NESTING_FETCH_LIBNEST2D CACHE)
    unset(LIBNEST2D_GIT_REPOSITORY CACHE)
    unset(LIBNEST2D_GIT_TAG CACHE)
    nestingalgo_unpack_archive_if_needed("${source_root}/3rd/libnest2d.zip" "${LIBNEST2D_SOURCE_DIR}" "CMakeLists.txt")

    if(DEFINED ENV{CPPHTTPLIB_INCLUDE_DIR} AND EXISTS "$ENV{CPPHTTPLIB_INCLUDE_DIR}/httplib.h")
        set(CPPHTTPLIB_INCLUDE_DIR "$ENV{CPPHTTPLIB_INCLUDE_DIR}")
    else()
        set(CPPHTTPLIB_INCLUDE_DIR "${source_root}/3rd")
    endif()

    if(NOT EXISTS "${CPPHTTPLIB_INCLUDE_DIR}/httplib.h")
        message(FATAL_ERROR "cpp-httplib header not found at ${CPPHTTPLIB_INCLUDE_DIR}/httplib.h")
    endif()

    if(NOT TARGET nesting_libnest2d_dep)
        add_library(nesting_libnest2d_dep INTERFACE)

        if(NOT EXISTS "${LIBNEST2D_SOURCE_DIR}/include/libnest2d")
            message(FATAL_ERROR "libnest2d source tree not found at ${LIBNEST2D_SOURCE_DIR}")
        endif()

        target_include_directories(nesting_libnest2d_dep INTERFACE "${LIBNEST2D_SOURCE_DIR}/include")
        target_compile_definitions(nesting_libnest2d_dep INTERFACE NESTING_WITH_LIBNEST2D=1)
        message(STATUS "libnest2d integration enabled from local source tree: ${LIBNEST2D_SOURCE_DIR}")
    endif()
endmacro()