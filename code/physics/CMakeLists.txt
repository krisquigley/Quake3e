# Jolt Physics and the engine's C wrapper (phys_jolt.cpp) as static libraries.
#
# Used two ways:
#   - from the root CMakeLists.txt with add_subdirectory(code/physics)
#   - on its own by the Makefile and tests/physics:
#       cmake -S code/physics -B build/physics -DCMAKE_BUILD_TYPE=Release
#       cmake --build build/physics
#     which leaves libqphys.a and libJolt.a in build/physics/lib.
#
# Jolt is a git submodule in code/thirdparty/JoltPhysics.

cmake_minimum_required(VERSION 3.20)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
	project(qphys LANGUAGES C CXX)
	if(NOT CMAKE_BUILD_TYPE)
		set(CMAKE_BUILD_TYPE Release)
	endif()
	set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
else()
	enable_language(CXX)
endif()

set(JOLT_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/JoltPhysics)
if(NOT EXISTS ${JOLT_ROOT}/Jolt/Jolt.cmake)
	message(FATAL_ERROR "Jolt Physics is missing from ${JOLT_ROOT}. Run: git submodule update --init")
endif()

# results must match on every machine: no FMA, no CPU-specific instructions
# beyond SSE4.2 on x86, so one binary behaves the same on every player's PC
set(CROSS_PLATFORM_DETERMINISTIC ON CACHE BOOL "" FORCE)
set(OBJECT_LAYER_BITS 32 CACHE STRING "" FORCE)
set(DOUBLE_PRECISION OFF CACHE BOOL "" FORCE)
foreach(opt USE_AVX USE_AVX2 USE_AVX512 USE_LZCNT USE_TZCNT USE_F16C USE_FMADD)
	set(${opt} OFF CACHE BOOL "" FORCE)
endforeach()

# only the library: no samples, tests, viewer, install rules or GPU compute
foreach(opt TARGET_UNIT_TESTS TARGET_HELLO_WORLD TARGET_PERFORMANCE_TEST TARGET_SAMPLES TARGET_VIEWER
		ENABLE_INSTALL ENABLE_OBJECT_STREAM ENABLE_ALL_WARNINGS INTERPROCEDURAL_OPTIMIZATION
		DEBUG_RENDERER_IN_DEBUG_AND_RELEASE PROFILER_IN_DEBUG_AND_RELEASE
		JPH_USE_DX12 JPH_USE_VK JPH_USE_MTL JPH_USE_CPU_COMPUTE
		FLOATING_POINT_EXCEPTIONS_ENABLED GENERATE_DEBUG_SYMBOLS)
	set(${opt} OFF CACHE BOOL "" FORCE)
endforeach()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Jolt compiles with a precompiled header (Jolt.h), which ccache can't reuse
# from one build to the next: CI sets QPHYS_NO_PCH where it caches the builds
if(DEFINED ENV{QPHYS_NO_PCH})
	set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
endif()

add_subdirectory(${JOLT_ROOT}/Build ${CMAKE_CURRENT_BINARY_DIR}/jolt EXCLUDE_FROM_ALL)

add_library(qphys STATIC phys_jolt.cpp phys_public.h)
target_include_directories(qphys PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(qphys PUBLIC Jolt)
set_target_properties(qphys PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
if(NOT MSVC)
	target_compile_options(qphys PRIVATE -ffp-contract=off -fno-exceptions -fno-rtti)
endif()
