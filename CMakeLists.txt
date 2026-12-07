CMAKE_MINIMUM_REQUIRED(VERSION 3.12)

PROJECT(quake3e)

SET(CNAME "quake3e")
SET(DNAME "quake3e.ded")

SET(RENDERER_PREFIX ${CNAME})

OPTION(USE_SDL "" ON)
OPTION(USE_CURL "" ON)
OPTION(USE_LOCAL_HEADERS "" ON)
OPTION(USE_VULKAN "" ON)
OPTION(USE_SYSTEM_JPEG "" OFF)
OPTION(USE_RENDERER_DLOPEN "" ON)
OPTION(BUILD_GAME_QVM "build the game QVMs (qagame, cgame, ui) and the q3lcc/q3asm tools" OFF)
OPTION(USE_JOLT "rigid-body physics (code/physics, Jolt) for trap_PhysicsBatch_KQ" ON)

# the default cl_renderer where the renderer is loaded at run time, valid
# options: opengl, vulkan. Vulkan, which falls back to OpenGL when it can't
# start (#317); OpenGL when there is no Vulkan renderer. A build that links
# one renderer in takes Vulkan if USE_VULKAN, OpenGL if not
IF(USE_VULKAN)
	SET(RENDERER_DEFAULT vulkan)
ELSE()
	SET(RENDERER_DEFAULT opengl)
ENDIF()

SET(CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake_modules)

# no fused multiply-add contraction, so floating-point results match on every
# target (collision on client and server, deterministic maths for QVMs)
IF(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
	add_compile_options(-ffp-contract=off)
	# a pointer passed as another type is an error, not a warning: typed
	# opaque handles then catch at compile time what a void * hid (#187,
	# #197). C only: it isn't a C++ option
	add_compile_options($<$<COMPILE_LANGUAGE:C>:-Werror=incompatible-pointer-types>)
ENDIF()

AUX_SOURCE_DIRECTORY(code/qcommon QCOMMON_SRCS)
# exclude platform-dependent QVM bytecode compilers
list(FILTER QCOMMON_SRCS EXCLUDE REGEX ".*vm_[alpx].*.c")
# add platform-dependent QVM bytecode compilers
IF(CMAKE_SYSTEM_PROCESSOR MATCHES AMD64|x86|i*86)
	IF(CMAKE_SYSTEM_PROCESSOR MATCHES AMD64)
		IF(WIN32)
			SET(BINEXT .x64)
		ELSE()
			SET(BINEXT .x86_64)
		ENDIF()
		SET(RENDEXT _x86_64)
	ELSE()
		#SET(BINEXT .x86)
		SET(RENDEXT _x86)
	ENDIF()
	list(APPEND QCOMMON_SRCS code/qcommon/vm_x86.c)
ELSEIF(CMAKE_SYSTEM_PROCESSOR MATCHES aarch64|arm64)
	SET(BINEXT .aarch64)
	SET(RENDEXT _aarch64)
	list(APPEND QCOMMON_SRCS code/qcommon/vm_aarch64.c)
ELSEIF(CMAKE_SYSTEM_PROCESSOR MATCHES arm*)
	SET(BINEXT .arm)
	SET(RENDEXT _arm)
	list(APPEND QCOMMON_SRCS code/qcommon/vm_armv7l.c)
ELSEIF(CMAKE_SYSTEM_PROCESSOR MATCHES "ppc64le|ppc64")
	IF(CMAKE_SYSTEM_PROCESSOR MATCHES "ppc64le")
		SET(BINEXT .ppc64le)
		SET(RENDEXT _ppc64le)
		list(APPEND QCOMMON_SRCS code/qcommon/vm_powerpc.c)
	ELSE()
		SET(BINEXT .ppc64)
		SET(RENDEXT _ppc64)
		list(APPEND QCOMMON_SRCS code/qcommon/vm_powerpc.c)
	ENDIF()
	ADD_COMPILE_OPTIONS(-mcpu=power8 -mvsx)
ELSE()
	TARGET_COMPILE_DEFINITIONS(qcommon PRIVATE -DNO_VM_COMPILED)
	TARGET_COMPILE_DEFINITIONS(qcommon_ded PRIVATE -DNO_VM_COMPILED)
ENDIF()

# botlib
AUX_SOURCE_DIRECTORY(code/botlib BOTLIB_SRCS)
ADD_LIBRARY(botlib OBJECT ${BOTLIB_SRCS})
TARGET_COMPILE_DEFINITIONS(botlib PRIVATE BOTLIB)

AUX_SOURCE_DIRECTORY(code/server SERVER_SRCS)
# skeletons and poses (#47), used by qcommon/skel_vm.c
AUX_SOURCE_DIRECTORY(code/skeleton SKELETON_SRCS)
list(APPEND SERVER_SRCS ${SKELETON_SRCS})
# strict IEEE single precision for bit-identical poses (code/skeleton/skel_public.h),
# and for the sound tracer's bit-identical fields: the tracer, its BVH and the
# scene's triangles (#357, code/client/snd_tracer.c)
SET(STRICT_FP_SRCS code/skeleton/skel.c code/client/snd_tracer.c code/client/snd_sp_bvh.c code/client/snd_geometry.c code/qcommon/perc_vm.c)
IF(MSVC)
	IF(CMAKE_SIZEOF_VOID_P EQUAL 4)
		SET_SOURCE_FILES_PROPERTIES(${STRICT_FP_SRCS} PROPERTIES COMPILE_OPTIONS "/fp:precise;/arch:SSE2")
	ELSE()
		SET_SOURCE_FILES_PROPERTIES(${STRICT_FP_SRCS} PROPERTIES COMPILE_OPTIONS "/fp:precise")
	ENDIF()
ELSE()
	IF(CMAKE_SIZEOF_VOID_P EQUAL 4 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86|i.86")
		SET_SOURCE_FILES_PROPERTIES(${STRICT_FP_SRCS} PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off;-msse2;-mfpmath=sse")
	ELSE()
		SET_SOURCE_FILES_PROPERTIES(${STRICT_FP_SRCS} PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off")
	ENDIF()
ENDIF()
list(REMOVE_ITEM SERVER_SRCS code/server/sv_rankings.c)

# universal binary
ADD_LIBRARY(qcommon OBJECT ${QCOMMON_SRCS} ${SERVER_SRCS})

# dedicated server
ADD_LIBRARY(qcommon_ded OBJECT ${QCOMMON_SRCS} ${SERVER_SRCS})
TARGET_COMPILE_DEFINITIONS(qcommon_ded PUBLIC DEDICATED)

IF(USE_JOLT)
	ADD_SUBDIRECTORY(code/physics)
	TARGET_COMPILE_DEFINITIONS(qcommon PRIVATE USE_JOLT)
	TARGET_COMPILE_DEFINITIONS(qcommon_ded PRIVATE USE_JOLT)
ENDIF()

IF(NO_VM_COMPILED)
	TARGET_COMPILE_DEFINITIONS(qcommon PRIVATE NO_VM_COMPILED)
	TARGET_COMPILE_DEFINITIONS(qcommon_ded PRIVATE NO_VM_COMPILED)
ENDIF()

# client + cURL
AUX_SOURCE_DIRECTORY(code/client CLIENT_SRCS)
IF(NOT USE_CURL)
	list(REMOVE_ITEM CLIENT_SRCS code/client/cl_curl.c)
ENDIF()

#ADD_LIBRARY(client OBJECT ${CLIENT_SRCS})

# jpeg
IF(USE_SYSTEM_JPEG)
	ADD_LIBRARY(client OBJECT ${CLIENT_SRCS})
	find_package(JPEG REQUIRED)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE -DUSE_SYSTEM_JPEG)
	TARGET_LINK_LIBRARIES(client ${JPEG_LIBRARIES})
ELSE()
	AUX_SOURCE_DIRECTORY(code/libjpeg JPEG_SRCS)
	#ADD_LIBRARY(jpeg ${JPEG_SRCS})
	#TARGET_LINK_LIBRARIES(client jpeg)
	ADD_LIBRARY(client OBJECT ${CLIENT_SRCS} ${JPEG_SRCS})
ENDIF()

# renderers: renderercommon holds the frontend that renderer and renderervk
# share; its files include "tr_local.h" from the backend's include directory
AUX_SOURCE_DIRECTORY(code/renderercommon RENDERER_COMMON_SRCS)
AUX_SOURCE_DIRECTORY(code/renderer RENDERER_GL_SRCS)
AUX_SOURCE_DIRECTORY(code/renderervk RENDERER_VK_SRCS)

IF(USE_RENDERER_DLOPEN)
	SET(AUX_SRCS
		code/qcommon/q_shared.c
		code/qcommon/puff.c
		code/qcommon/q_math.c
	)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE USE_RENDERER_DLOPEN RENDERER_PREFIX="${RENDERER_PREFIX}" RENDERER_DEFAULT=${RENDERER_DEFAULT})

	ADD_LIBRARY(${RENDERER_PREFIX}_opengl${RENDEXT} SHARED ${RENDERER_GL_SRCS} ${RENDERER_COMMON_SRCS} ${AUX_SRCS})
	TARGET_COMPILE_DEFINITIONS(${RENDERER_PREFIX}_opengl${RENDEXT} PRIVATE USE_RENDERER_DLOPEN)
	TARGET_INCLUDE_DIRECTORIES(${RENDERER_PREFIX}_opengl${RENDEXT} PRIVATE code/renderer)
	SET_TARGET_PROPERTIES(${RENDERER_PREFIX}_opengl${RENDEXT} PROPERTIES PREFIX "")

	ADD_LIBRARY(${RENDERER_PREFIX}_vulkan${RENDEXT} SHARED ${RENDERER_VK_SRCS} ${RENDERER_COMMON_SRCS} ${AUX_SRCS})
	TARGET_COMPILE_DEFINITIONS(${RENDERER_PREFIX}_vulkan${RENDEXT} PRIVATE USE_RENDERER_DLOPEN)
	TARGET_INCLUDE_DIRECTORIES(${RENDERER_PREFIX}_vulkan${RENDEXT} PRIVATE code/renderervk)
	SET_TARGET_PROPERTIES(${RENDERER_PREFIX}_vulkan${RENDEXT} PROPERTIES PREFIX "")
ELSE()
	IF(USE_VULKAN)
		ADD_LIBRARY(${RENDERER_PREFIX}_vulkan OBJECT ${RENDERER_VK_SRCS} ${RENDERER_COMMON_SRCS})
		TARGET_INCLUDE_DIRECTORIES(${RENDERER_PREFIX}_vulkan PRIVATE code/renderervk)
	ELSE()
		ADD_LIBRARY(${RENDERER_PREFIX}_opengl OBJECT ${RENDERER_GL_SRCS} ${RENDERER_COMMON_SRCS})
		TARGET_INCLUDE_DIRECTORIES(${RENDERER_PREFIX}_opengl PRIVATE code/renderer)
	ENDIF()
ENDIF()

# common function, window system
IF(UNIX)
	SET (Q3_SRCS
		code/unix/unix_main.c
		code/unix/unix_shared.c
		code/unix/linux_signals.c)

	IF(USE_SDL)
		AUX_SOURCE_DIRECTORY(code/sdl Q3_UI_SRCS)
		# PipeWire output (#7) on Linux, where its headers are: libpipewire
		# is loaded at run time, so only the headers are needed (no link)
		IF(CMAKE_SYSTEM_NAME STREQUAL "Linux")
			find_package(PkgConfig QUIET)
			IF(PKG_CONFIG_FOUND)
				pkg_check_modules(PIPEWIRE QUIET libpipewire-0.3)
			ENDIF()
			IF(PIPEWIRE_FOUND)
				list(APPEND Q3_UI_SRCS code/unix/pipewire_snd.c)
			ENDIF()
		ENDIF()
		# Core Audio output (#7) on macOS
		IF(APPLE)
			list(APPEND Q3_UI_SRCS code/unix/coreaudio_snd.c)
		ENDIF()
	ELSE()
		SET(Q3_UI_SRCS
			code/unix/linux_glimp.c
			code/unix/linux_qgl.c
			code/unix/linux_snd.c
			code/unix/x11_dga.c
			code/unix/x11_randr.c
			code/unix/x11_vidmode.c)
		IF(USE_VULKAN)
			list(APPEND Q3_UI_SRCS code/unix/linux_qvk.c)
		ENDIF()
	ENDIF()

	IF(APPLE)
		SET(EXE_TYPE MACOSX_BUNDLE)
		list(APPEND Q3_SRCS code/unix/quake3_flat.icns)
		set_source_files_properties(code/unix/quake3_flat.icns PROPERTIES
			MACOSX_PACKAGE_LOCATION Resources)
		SET(MACOSX_BUNDLE_ICON_FILE quake3_flat.icns)
	ENDIF()
ELSEIF(WIN32)
	SET(EXE_TYPE WIN32)
	IF(MSVC)
		SET(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /MANIFEST:NO")
		ADD_COMPILE_DEFINITIONS(_CRT_SECURE_NO_WARNINGS) # v3.12+
	ENDIF()

	SET(Q3_SRCS
		code/win32/win_main.c
		code/win32/win_shared.c
		code/win32/win_syscon.c
		code/win32/win_resource.rc)

	SET(Q3_UI_SRCS
		code/win32/win_gamma.c
		code/win32/win_glimp.c
		code/win32/win_input.c
		code/win32/win_minimize.c
		code/win32/win_qgl.c
		code/win32/win_snd.c
		code/win32/win_wndproc.c)
	IF(USE_VULKAN)
		list(APPEND Q3_UI_SRCS code/win32/win_qvk.c)
	ENDIF()
ENDIF(UNIX)

ADD_LIBRARY(q3ui OBJECT ${Q3_UI_SRCS})

IF(NOT MSVC)
	IF(USE_SDL)
		find_package(SDL2 REQUIRED)
		TARGET_LINK_LIBRARIES(q3ui SDL2::Main)
		IF(PIPEWIRE_FOUND)
			TARGET_COMPILE_DEFINITIONS(q3ui PRIVATE USE_PIPEWIRE)
			TARGET_INCLUDE_DIRECTORIES(q3ui PRIVATE ${PIPEWIRE_INCLUDE_DIRS})
		ENDIF()
		IF(APPLE)
			TARGET_COMPILE_DEFINITIONS(q3ui PRIVATE USE_COREAUDIO)
			TARGET_LINK_LIBRARIES(q3ui "-framework AudioToolbox" "-framework CoreAudio" "-framework CoreFoundation")
		ENDIF()
	ELSEIF(UNIX)
		find_package (X11 REQUIRED)
		TARGET_LINK_LIBRARIES(q3ui ${X11_LIBRARIES})
	ENDIF()
ENDIF()

IF(USE_VULKAN)
	TARGET_COMPILE_DEFINITIONS(q3ui PRIVATE USE_VULKAN_API)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE USE_VULKAN_API)
ENDIF()

IF(USE_RENDERER_DLOPEN OR NOT USE_VULKAN)
	TARGET_COMPILE_DEFINITIONS(q3ui PRIVATE USE_OPENGL_API)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE USE_OPENGL_API)
ENDIF()

# client executable

ADD_EXECUTABLE(${CNAME}${BINEXT} ${EXE_TYPE} ${Q3_SRCS})
TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} qcommon botlib client q3ui)
#TARGET_LINK_OPTIONS(${CNAME} PRIVATE -fno-pie) # v3.13+

IF(NOT USE_RENDERER_DLOPEN)
	IF(USE_VULKAN)
		TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} ${RENDERER_PREFIX}_vulkan)
	ELSE()
		TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} ${RENDERER_PREFIX}_opengl)
	ENDIF()
ENDIF()

# the HRTF tables s_hrtfData names by default, with their licence and notice
# (data/hrtf: SADIE II D1, Apache 2.0, #340), into baseq3/hrtf/ beside the
# client's binary, where it looks for them (in a macOS bundle, Contents/MacOS).
# A target of its own, so a changed file is copied again without a relink
SET(HRTF_DATA_FILES sadie2-d1-48k.hrtf LICENSE.txt NOTICE)
SET(HRTF_DATA_OUT)
FOREACH(F ${HRTF_DATA_FILES})
	LIST(APPEND HRTF_DATA_OUT ${CMAKE_CURRENT_BINARY_DIR}/hrtf-stamp/${F})
	ADD_CUSTOM_COMMAND(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/hrtf-stamp/${F}
		COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:${CNAME}${BINEXT}>/baseq3/hrtf
		COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/data/hrtf/${F} $<TARGET_FILE_DIR:${CNAME}${BINEXT}>/baseq3/hrtf/${F}
		COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/data/hrtf/${F} ${CMAKE_CURRENT_BINARY_DIR}/hrtf-stamp/${F}
		DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/data/hrtf/${F})
ENDFOREACH()
ADD_CUSTOM_TARGET(hrtf_data ALL DEPENDS ${HRTF_DATA_OUT})
ADD_DEPENDENCIES(hrtf_data ${CNAME}${BINEXT})

# dedicated server executable

ADD_EXECUTABLE(${DNAME}${BINEXT} ${EXE_TYPE} ${Q3_SRCS})
TARGET_LINK_LIBRARIES(${DNAME}${BINEXT} qcommon_ded botlib)
#TARGET_LINK_OPTIONS(${DNAME} PRIVATE -fno-pie) # v3.13+

IF(WIN32)
	TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} winmm comctl32 ws2_32)
	TARGET_LINK_LIBRARIES(${DNAME}${BINEXT} winmm comctl32 ws2_32)
ELSE()
	TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} m ${CMAKE_DL_LIBS})
	TARGET_LINK_LIBRARIES(${DNAME}${BINEXT} m ${CMAKE_DL_LIBS})
ENDIF()

IF(USE_JOLT)
	TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} qphys)
	TARGET_LINK_LIBRARIES(${DNAME}${BINEXT} qphys)
ENDIF()

# game QVMs (separate module, talks to the engine only through the syscall API)
IF(BUILD_GAME_QVM)
	INCLUDE(GameQVM)
ENDIF()
