# Builds phys_test against code/physics. See run_physics_tests.py.
cmake_minimum_required(VERSION 3.20)
project(phys_test LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../code/physics ${CMAKE_BINARY_DIR}/physics)

add_executable(phys_test phys_test.c)
set_target_properties(phys_test PROPERTIES C_STANDARD 99 LINKER_LANGUAGE CXX)
target_link_libraries(phys_test PRIVATE qphys)
if(NOT MSVC)
	target_compile_options(phys_test PRIVATE -ffp-contract=off)
	target_link_libraries(phys_test PRIVATE m)
endif()
