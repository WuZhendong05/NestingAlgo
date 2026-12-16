cmake_minimum_required(VERSION 3.15)
project(NestingAlgo VERSION 1.0.0 LANGUAGES CXX)

include(GNUInstallDirs)

option(NESTINGALGO_BUILD_TEST_BINARIES "Build test executables alongside runtime targets." ON)
option(NESTINGALGO_ENABLE_PACKAGING "Enable CPack installer generation support." ON)
option(NESTINGALGO_PACKAGE_RESULT_EDITOR "Install result_editor static assets into packages." ON)
option(NESTINGALGO_DEBUG_VIEW "Enable Boost.Geometry debug visualization (requires Boost)." OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

enable_testing()
add_subdirectory(src)

if(NESTINGALGO_BUILD_TEST_BINARIES AND IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/test")
	add_subdirectory(test)
endif()

if(NESTINGALGO_ENABLE_PACKAGING)
	include("${CMAKE_CURRENT_SOURCE_DIR}/src/cmake/NestingAlgoPackaging.cmake")
endif()
