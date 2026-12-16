cmake_minimum_required(VERSION 3.15)
project(NestingAlgoTests)
set(CMAKE_CXX_STANDARD 20)

function(nestingalgo_add_test_module module_name)
    set(module_dir "${CMAKE_CURRENT_SOURCE_DIR}/${module_name}")
    set(module_cmake "${module_dir}/CMakeLists.txt")
    if(IS_DIRECTORY "${module_dir}" AND EXISTS "${module_cmake}")
        add_subdirectory("${module_name}")
    endif()
endfunction()

function(nestingalgo_install_test_binary target_name)
    if(TARGET ${target_name})
        install(TARGETS ${target_name}
            RUNTIME DESTINATION bin/tools
            CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
        )
        if(MSVC)
            install(FILES
                "$<TARGET_PDB_FILE:${target_name}>"
                DESTINATION bin/tools
                CONFIGURATIONS Debug Release RelWithDebInfo MinSizeRel
                OPTIONAL
            )
        endif()
    endif()
endfunction()

nestingalgo_add_test_module(http)
nestingalgo_add_test_module(integration)
nestingalgo_add_test_module(contour)
nestingalgo_add_test_module(nesting)
nestingalgo_add_test_module(result_editor)
