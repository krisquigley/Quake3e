# Builds rollback_proto against code/physics. See README.md.
cmake_minimum_required(VERSION 3.20)
project(rollback_proto LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../code/physics ${CMAKE_BINARY_DIR}/physics)

add_executable(rollback_proto rollback_proto.c)
set_target_properties(rollback_proto PROPERTIES C_STANDARD 99 LINKER_LANGUAGE CXX)
target_link_libraries(rollback_proto PRIVATE qphys)
if(NOT MSVC)
	target_compile_options(rollback_proto PRIVATE -ffp-contract=off -Wall)
	target_link_libraries(rollback_proto PRIVATE m)
endif()
